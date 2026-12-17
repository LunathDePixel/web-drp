#define DISCORDPP_IMPLEMENTATION
#include <discordpp.h>

#include <nlohmann/json.hpp>

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

using json = nlohmann::json;

namespace {

constexpr size_t kMaxLineBytes = 64 * 1024;
constexpr size_t kMaxWriteBacklogBytes = 1024 * 1024;
constexpr size_t kMaxConnections = 64;

uint64_t g_applicationId = 0;
std::string g_joinUrlBase;

std::atomic<bool> g_running{true};

void handleSignal(int) { g_running = false; }

void logLine(const std::string& line) {
    std::cout << line << std::endl;
}

uint64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

struct IpcConnection {
    int fd = -1;
    std::string readBuffer;
    std::string writeBuffer;
    bool dead = false;
};

std::vector<IpcConnection> g_connections;

void flushConnection(IpcConnection& conn) {
    while (!conn.dead && !conn.writeBuffer.empty()) {
        ssize_t n = ::send(conn.fd, conn.writeBuffer.data(), conn.writeBuffer.size(), MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            conn.dead = true;
            return;
        }
        conn.writeBuffer.erase(0, static_cast<size_t>(n));
    }
}

void broadcast(const json& message) {
    const std::string payload = message.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
    for (auto& conn : g_connections) {
        if (conn.dead) continue;
        if (conn.writeBuffer.size() + payload.size() > kMaxWriteBacklogBytes) {
            logLine("IPC client (fd=" + std::to_string(conn.fd) + ") is not reading, dropping it");
            conn.dead = true;
            continue;
        }
        conn.writeBuffer += payload;
        flushConnection(conn);
    }
}

void sweepConnections() {
    for (auto it = g_connections.begin(); it != g_connections.end();) {
        if (it->dead) {
            logLine("IPC client disconnected (fd=" + std::to_string(it->fd) + ")");
            ::close(it->fd);
            it = g_connections.erase(it);
        } else {
            ++it;
        }
    }
}

std::string requireString(const json& msg, const char* key) {
    auto it = msg.find(key);
    if (it == msg.end() || !it->is_string() || it->get_ref<const std::string&>().empty()) {
        throw std::invalid_argument(std::string("Missing or invalid string field \"") + key + "\"");
    }
    return it->get<std::string>();
}

std::string optionalString(const json& msg, const char* key, const std::string& fallback) {
    auto it = msg.find(key);
    if (it == msg.end() || it->is_null()) return fallback;
    if (!it->is_string()) {
        throw std::invalid_argument(std::string("Field \"") + key + "\" must be a string");
    }
    return it->get<std::string>();
}

struct PresenceData {
    std::string state;
    std::string details;
    std::string targetId;
    std::string buttonLabel;
};

PresenceData parsePresence(const json& msg) {
    PresenceData p;
    p.state = optionalString(msg, "state", "");
    p.details = optionalString(msg, "details", "");
    p.targetId = optionalString(msg, "targetId", "");
    p.buttonLabel = optionalString(msg, "buttonLabel", "");
    if (p.buttonLabel.empty()) p.buttonLabel = "Join";
    return p;
}

std::string encodeUrlPath(const std::string& in) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : in) {
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                           c == '-' || c == '.' || c == '_' || c == '~' || c == '/';
        if (plain) {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0x0F];
        }
    }
    return out;
}

struct UserSession {
    std::shared_ptr<discordpp::Client> client;
    std::optional<PresenceData> pendingPresence;
    std::optional<std::string> relinkToken;
    bool disconnecting = false;
    bool closed = false;
    uint64_t startedAtMs = 0;
};

std::unordered_map<std::string, UserSession> g_sessions;

void createSession(const std::string& userId, const std::string& accessToken);

void applyPresence(const std::string& userId, const PresenceData& presence) {
    auto sessionIt = g_sessions.find(userId);
    if (sessionIt == g_sessions.end()) return;

    discordpp::Activity activity;
    activity.SetType(discordpp::ActivityTypes::Playing);
    activity.SetState(presence.state);
    activity.SetDetails(presence.details);

    discordpp::ActivityTimestamps timestamps;
    timestamps.SetStart(sessionIt->second.startedAtMs);
    activity.SetTimestamps(std::move(timestamps));

    if (!presence.targetId.empty() && !g_joinUrlBase.empty()) {
        discordpp::ActivityButton joinButton;
        joinButton.SetLabel(presence.buttonLabel);
        joinButton.SetUrl(g_joinUrlBase + encodeUrlPath(presence.targetId));
        activity.AddButton(std::move(joinButton));
    }

    sessionIt->second.client->UpdateRichPresence(activity, [userId](discordpp::ClientResult result) {
        json event = {{"type", "presenceResult"}, {"userId", userId}, {"success", result.Successful()}};
        if (!result.Successful()) event["error"] = result.Error();
        broadcast(event);
    });
}

void beginDisconnect(UserSession& session) {
    session.relinkToken.reset();
    session.pendingPresence.reset();

    const auto status = session.client->GetStatus();
    if (status == discordpp::Client::Status::Disconnected) {
        session.closed = true;
        return;
    }
    if (session.disconnecting) return;

    session.disconnecting = true;
    if (status == discordpp::Client::Status::Ready) session.client->ClearRichPresence();
    session.client->Disconnect();
}

void reapSessions(bool allowRelink) {
    std::vector<UserSession> finished;
    std::vector<std::pair<std::string, std::string>> relinks;

    for (auto it = g_sessions.begin(); it != g_sessions.end();) {
        if (!it->second.closed) {
            ++it;
            continue;
        }
        if (allowRelink && it->second.relinkToken) {
            relinks.emplace_back(it->first, *it->second.relinkToken);
        }
        finished.push_back(std::move(it->second));
        it = g_sessions.erase(it);
    }

    finished.clear();

    for (const auto& [userId, token] : relinks) {
        createSession(userId, token);
    }
}

void createSession(const std::string& userId, const std::string& accessToken) {
    auto client = std::make_shared<discordpp::Client>();
    client->SetApplicationId(g_applicationId);

    client->SetStatusChangedCallback(
        [userId](discordpp::Client::Status status, discordpp::Client::Error error, int32_t errorDetail) {
            logLine("[" + userId + "] status=" + discordpp::Client::StatusToString(status) +
                    " error=" + discordpp::Client::ErrorToString(error) +
                    " errorDetail=" + std::to_string(errorDetail));

            const bool hasError = error != discordpp::Client::Error::None;
            broadcast({{"type", "status"},
                       {"userId", userId},
                       {"status", discordpp::Client::StatusToString(status)},
                       {"error", discordpp::Client::ErrorToString(error)},
                       {"errorDetail", errorDetail}});

            auto sessionIt = g_sessions.find(userId);
            if (sessionIt == g_sessions.end()) return;
            UserSession& session = sessionIt->second;

            if (status == discordpp::Client::Status::Ready && session.pendingPresence) {
                const PresenceData presence = *session.pendingPresence;
                session.pendingPresence.reset();
                applyPresence(userId, presence);
            }

            if (status == discordpp::Client::Status::Disconnected) {
                if (!session.disconnecting) {
                    broadcast({{"type", "invalidSession"},
                               {"userId", userId},
                               {"error", discordpp::Client::ErrorToString(error)},
                               {"errorDetail", errorDetail}});
                }
                session.closed = true;
            } else if (hasError) {
                broadcast({{"type", "error"}, {"userId", userId}, {"message", discordpp::Client::ErrorToString(error)}});
            }
        });

    client->SetTokenExpirationCallback([userId]() {
        logLine("[" + userId + "] token expiring");
        broadcast({{"type", "tokenExpiring"}, {"userId", userId}});
    });

    UserSession session;
    session.client = client;
    session.startedAtMs = nowMs();
    g_sessions.emplace(userId, std::move(session));

    client->UpdateToken(discordpp::AuthorizationTokenType::Bearer, accessToken,
                         [userId, client](discordpp::ClientResult result) {
                             logLine("[" + userId + "] token update success=" + std::to_string(result.Successful()));
                             if (result.Successful()) {
                                 client->Connect();
                                 return;
                             }
                             broadcast({{"type", "error"}, {"userId", userId}, {"message", result.Error()}});
                             auto it = g_sessions.find(userId);
                             if (it != g_sessions.end() && it->second.client == client) {
                                 it->second.closed = true;
                             }
                         });
}

void handleLink(const json& msg) {
    const std::string userId = requireString(msg, "userId");
    const std::string accessToken = requireString(msg, "accessToken");

    auto sessionIt = g_sessions.find(userId);
    if (sessionIt == g_sessions.end()) {
        createSession(userId, accessToken);
        return;
    }

    UserSession& session = sessionIt->second;
    if (session.disconnecting) {
        session.relinkToken = accessToken;
        return;
    }

    auto client = session.client;
    client->UpdateToken(discordpp::AuthorizationTokenType::Bearer, accessToken,
                         [userId, client](discordpp::ClientResult result) {
                             logLine("[" + userId + "] token refresh success=" + std::to_string(result.Successful()));
                             if (!result.Successful()) {
                                 broadcast({{"type", "error"}, {"userId", userId}, {"message", result.Error()}});
                                 return;
                             }
                             const auto status = client->GetStatus();
                             if (status != discordpp::Client::Status::Ready &&
                                 status != discordpp::Client::Status::Connecting &&
                                 status != discordpp::Client::Status::Connected) {
                                 client->Connect();
                             }
                         });
}

void handlePresence(const json& msg) {
    const std::string userId = requireString(msg, "userId");
    const PresenceData presence = parsePresence(msg);

    auto sessionIt = g_sessions.find(userId);
    if (sessionIt == g_sessions.end() || sessionIt->second.disconnecting) {
        broadcast({{"type", "error"}, {"userId", userId}, {"message", "No active session for presence update."}});
        return;
    }

    if (sessionIt->second.client->GetStatus() == discordpp::Client::Status::Ready) {
        applyPresence(userId, presence);
    } else {
        sessionIt->second.pendingPresence = presence;
    }
}

void handleUnlink(const json& msg) {
    const std::string userId = requireString(msg, "userId");
    auto sessionIt = g_sessions.find(userId);
    if (sessionIt == g_sessions.end()) return;
    beginDisconnect(sessionIt->second);
}

void handleMessage(const std::string& line) {
    json msg = json::parse(line, nullptr, false);
    if (msg.is_discarded() || !msg.is_object()) {
        logLine("Ignoring message that is not a JSON object");
        broadcast({{"type", "error"}, {"message", "Message must be a JSON object on a single line."}});
        return;
    }

    try {
        const std::string type = optionalString(msg, "type", "");
        if (type == "link") {
            handleLink(msg);
        } else if (type == "presence") {
            handlePresence(msg);
        } else if (type == "unlink") {
            handleUnlink(msg);
        } else {
            throw std::invalid_argument("Unknown message type \"" + type + "\"");
        }
    } catch (const std::exception& e) {
        logLine(std::string("Rejected message: ") + e.what());
        json error = {{"type", "error"}, {"message", e.what()}};
        auto userIt = msg.find("userId");
        if (userIt != msg.end() && userIt->is_string()) error["userId"] = *userIt;
        broadcast(error);
    }
}

void readFromConnection(IpcConnection& conn) {
    char buf[4096];
    const ssize_t n = ::read(conn.fd, buf, sizeof(buf));
    if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) return;
        conn.dead = true;
        return;
    }
    if (n == 0) {
        conn.dead = true;
        return;
    }

    conn.readBuffer.append(buf, static_cast<size_t>(n));

    size_t start = 0;
    size_t newlinePos;
    while (!conn.dead && (newlinePos = conn.readBuffer.find('\n', start)) != std::string::npos) {
        const std::string line = conn.readBuffer.substr(start, newlinePos - start);
        start = newlinePos + 1;
        if (!line.empty()) handleMessage(line);
    }
    conn.readBuffer.erase(0, start);

    if (conn.readBuffer.size() > kMaxLineBytes) {
        logLine("IPC client (fd=" + std::to_string(conn.fd) + ") sent an oversized line, dropping it");
        conn.dead = true;
    }
}

bool fillSockaddr(const std::string& path, sockaddr_un& addr) {
    if (path.size() >= sizeof(addr.sun_path)) {
        std::cerr << "Socket path is too long (max " << sizeof(addr.sun_path) - 1 << " bytes): " << path
                  << std::endl;
        return false;
    }
    addr = {};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);
    return true;
}

bool socketInUse(const sockaddr_un& addr) {
    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    const bool inUse = ::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0;
    ::close(fd);
    return inUse;
}

int createListenSocket(const std::string& socketPath) {
    sockaddr_un addr;
    if (!fillSockaddr(socketPath, addr)) return -1;

    struct stat st;
    if (::lstat(socketPath.c_str(), &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            std::cerr << socketPath << " exists and is not a socket, refusing to remove it" << std::endl;
            return -1;
        }
        if (socketInUse(addr)) {
            std::cerr << "Another daemon is already listening on " << socketPath << std::endl;
            return -1;
        }
        ::unlink(socketPath.c_str());
    }

    int listenFd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listenFd < 0) {
        std::cerr << "Function socket() failed with error: " << std::strerror(errno) << std::endl;
        return -1;
    }

    const mode_t oldMask = ::umask(077);
    const int bindResult = ::bind(listenFd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    const int bindErrno = errno;
    ::umask(oldMask);
    if (bindResult < 0) {
        std::cerr << "Function bind() failed with error: " << std::strerror(bindErrno) << std::endl;
        ::close(listenFd);
        return -1;
    }

    if (::listen(listenFd, 16) < 0) {
        std::cerr << "Function listen() failed with error: " << std::strerror(errno) << std::endl;
        ::close(listenFd);
        ::unlink(socketPath.c_str());
        return -1;
    }

    return listenFd;
}

void acceptConnections(int listenFd) {
    for (;;) {
        int clientFd = ::accept4(listenFd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (clientFd < 0) return;

        if (g_connections.size() >= kMaxConnections) {
            logLine("Too many IPC clients, rejecting a new connection");
            ::close(clientFd);
            continue;
        }
        IpcConnection conn;
        conn.fd = clientFd;
        g_connections.push_back(std::move(conn));
        logLine("IPC client connected (fd=" + std::to_string(clientFd) + ")");
    }
}

}  // namespace

int main(int argc, char** argv) {
    const std::string socketPath = argc > 1 ? argv[1] : "./daemon.sock";

    const char* applicationIdEnv = std::getenv("DISCORD_APPLICATION_ID");
    if (!applicationIdEnv || !*applicationIdEnv) {
        std::cerr << "DISCORD_APPLICATION_ID environment variable is required!" << std::endl;
        return 1;
    }
    try {
        g_applicationId = std::stoull(applicationIdEnv);
    } catch (const std::exception&) {
        std::cerr << "DISCORD_APPLICATION_ID must be numeric!" << std::endl;
        return 1;
    }

    if (const char* joinUrlBaseEnv = std::getenv("JOIN_URL_BASE")) {
        g_joinUrlBase = joinUrlBaseEnv;
    }

    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);
    std::signal(SIGPIPE, SIG_IGN);

    const int listenFd = createListenSocket(socketPath);
    if (listenFd < 0) return 1;

    logLine("Daemon listening on: " + socketPath);

    while (g_running) {
        discordpp::RunCallbacks();
        reapSessions(true);
        sweepConnections();

        std::vector<pollfd> pollFds;
        pollFds.push_back({listenFd, POLLIN, 0});
        for (const auto& conn : g_connections) {
            short events = POLLIN;
            if (!conn.writeBuffer.empty()) events |= POLLOUT;
            pollFds.push_back({conn.fd, events, 0});
        }

        if (::poll(pollFds.data(), pollFds.size(), 16) <= 0) continue;

        for (size_t i = 0; i + 1 < pollFds.size(); i++) {
            IpcConnection& conn = g_connections[i];
            const short revents = pollFds[i + 1].revents;

            if (revents & POLLOUT) flushConnection(conn);
            if (!conn.dead && (revents & (POLLIN | POLLHUP | POLLERR))) readFromConnection(conn);
        }

        if (pollFds[0].revents & POLLIN) acceptConnections(listenFd);
    }

    logLine("Clearing presence and disconnecting " + std::to_string(g_sessions.size()) + " session(s)...");
    for (auto& [userId, session] : g_sessions) {
        beginDisconnect(session);
    }

    const auto shutdownDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < shutdownDeadline) {
        reapSessions(false);
        if (g_sessions.empty()) break;
        discordpp::RunCallbacks();
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }

    logLine("Shutdown complete");
    for (auto& conn : g_connections) ::close(conn.fd);
    ::close(listenFd);
    ::unlink(socketPath.c_str());
    return 0;
}
