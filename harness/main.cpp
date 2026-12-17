#define DISCORDPP_IMPLEMENTATION
#include <discordpp.h>

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> g_running{true};

void handleSignal(int) { g_running = false; }

long readVmRssKb() {
    std::ifstream status("/proc/self/status");
    std::string line;
    while (std::getline(status, line)) {
        if (line.rfind("VmRSS:", 0) == 0) {
            std::istringstream iss(line.substr(6));
            long kb = 0;
            iss >> kb;
            return kb;
        }
    }
    return -1;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> tokens;
    for (int i = 1; i < argc; i++) tokens.push_back(argv[i]);
    if (tokens.empty() && !isatty(0)) {
        std::string line;
        while (std::getline(std::cin, line)) {
            if (!line.empty()) tokens.push_back(line);
        }
    }
    if (tokens.empty()) {
        std::cerr << "Usage: DISCORD_APPLICATION_ID=<id> harness < tokens.txt   (1 token per line)\n"
                  << "   or: DISCORD_APPLICATION_ID=<id> harness <access_token> [access_token...]\n";
        return 1;
    }

    const char* applicationIdEnv = std::getenv("DISCORD_APPLICATION_ID");
    if (!applicationIdEnv || !*applicationIdEnv) {
        std::cerr << "The DISCORD_APPLICATION_ID environment variable is required!" << std::endl;
        return 1;
    }
    uint64_t applicationId = 0;
    try {
        applicationId = std::stoull(applicationIdEnv);
    } catch (const std::exception&) {
        std::cerr << "The DISCORD_APPLICATION_ID must be numeric!" << std::endl;
        return 1;
    }

    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);

    std::vector<std::shared_ptr<discordpp::Client>> clients;

    std::cout << "VmRSS before creating any clients: " << readVmRssKb() << " kB" << std::endl;

    for (size_t n = 0; n < tokens.size(); n++) {
        const int i = static_cast<int>(n) + 1;
        auto client = std::make_shared<discordpp::Client>();
        client->SetApplicationId(applicationId);

        client->SetStatusChangedCallback([weak = std::weak_ptr<discordpp::Client>(client), i](
                                             discordpp::Client::Status status, discordpp::Client::Error error,
                                             int32_t errorDetail) {
            std::cout << "[CLI " << i << "] status: " << discordpp::Client::StatusToString(status)
                      << " error: " << discordpp::Client::ErrorToString(error)
                      << " error detail: " << errorDetail << std::endl;

            if (status != discordpp::Client::Status::Ready) return;
            auto self = weak.lock();
            if (!self) return;

            discordpp::Activity activity;
            activity.SetType(discordpp::ActivityTypes::Playing);
            activity.SetState("State test " + std::to_string(i));
            activity.SetDetails("Details test");

            self->UpdateRichPresence(activity, [i](discordpp::ClientResult result) {
                std::cout << "[CLI " << i << "] presence updated: " << result.Successful();
                if (!result.Successful()) std::cout << " error=" << result.Error();
                std::cout << std::endl;
                std::cout << "VmRSS after client " << i << " ready and presence: " << readVmRssKb() << " kB"
                          << std::endl;
            });
        });

        client->SetTokenExpirationCallback(
            [i]() { std::cout << "[CLI " << i << "] token expiration callback fired!" << std::endl; });

        std::cout << "[CLI " << i << "] updating token..." << std::endl;
        client->UpdateToken(discordpp::AuthorizationTokenType::Bearer, tokens[n],
                             [client, i](discordpp::ClientResult result) {
                                 std::cout << "[CLI " << i << "] token update success: " << result.Successful();
                                 if (!result.Successful()) std::cout << " error: " << result.Error();
                                 std::cout << std::endl;
                                 if (result.Successful()) {
                                     std::cout << "[CLI " << i << "] connecting..." << std::endl;
                                     client->Connect();
                                 }
                             });

        clients.push_back(client);
    }

    std::cout << "Entering callbacks loop, press Ctrl+C to exit." << std::endl;
    while (g_running) {
        discordpp::RunCallbacks();
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }

    std::cout << "Shutting down, clearing presence and disconnecting " << clients.size() << " client(s)..."
              << std::endl;
    for (auto& client : clients) {
        if (client->GetStatus() == discordpp::Client::Status::Ready) client->ClearRichPresence();
        client->Disconnect();
    }

    auto allDisconnected = [&clients]() {
        for (const auto& client : clients) {
            if (client->GetStatus() != discordpp::Client::Status::Disconnected) return false;
        }
        return true;
    };
    const auto shutdownDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!allDisconnected() && std::chrono::steady_clock::now() < shutdownDeadline) {
        discordpp::RunCallbacks();
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }

    std::cout << "Shutdown complete" << std::endl;
    return 0;
}
