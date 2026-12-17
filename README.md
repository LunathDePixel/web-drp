Daemon that posts a presence for your websites linked Discord users via OAuth!

It uses Discord's Social SDK. https://discord.com/developers/docs/social-sdk

This comes in two parts:

The daemon, it keeps one Discord connection per linked user.
Your backend tells what you want to post to it and is performed over the socket with JSON.

The harness/cli tool for testing.

These are not required within your backend repository, and can be used in a separate repository.

## Before you start

The SDK is not included, and you must install it from the portal itself.

Step One: Make or open an app in the Discord Developer Portal. https://discord.com/developers/applications and turn on Social SDK access.

Step Two: Download the SDK and extract it.

You should end up with these files:

sdk/discord_social_sdk/include/discordpp.h, and sdk/discord_social_sdk/lib/release/libdiscord_partner_sdk.so (for Linux)

Final Step: Install the required packages.

nlohmann-json3-dev and libpulse0, preferably using apt get.

Nlohmann is for the JSON messages. LibPulse is required as per Discord's SDK rules, don't ask me why.

## Building

Run 'make' with the terminal of the folder you changed directories into.

If the SDK files are missing, make stops and notifies you.

This gives you both the daemon and harness binaries, with both finding the SDK lib on their own at runtime without any extra configuration.

## Harness

Run it with one access token per line in a file, so they stay out of your shell history:

DISCORD_APPLICATION_ID=<application identifier> harness/harness < tokens.txt

Passing the tokens as arguments still works too.

## Running

DISCORD_APPLICATION_ID is required as it is your own applications identifier.

JOIN_URL_BASE is optional, it adds an additional button to the presence.

The button links to it if the presence update has a targetId set.

The targetId is percent-encoded when added to the URL, except for slashes.

The socket path is optional too, defaults at ./daemon.sock.

The socket is only accessible by the user running the daemon, as access tokens go through it. The daemon won't start if another one is already listening on the same path.

Once the daemon has started, send it the appropriate JSON from your preferred backend!

What you would send:

{"type":"link","userId":"...","accessToken":"..."} connects a user. {"type":"presence","userId":"...","state":"...","details":"...","targetId":"...","buttonLabel":"..."} updates what they're doing. {"type":"unlink","userId":"..."} clears their presence and disconnects it.

Sending link again for a user who is already connected gives them a fresh token, use it when you receive tokenExpiring.
If the user is in the middle of an unlink, the link goes through once it has finished.

What you would receive:

{"type":"status","userId":"...","status":"...","error":"...","errorDetail":0} {"type":"tokenExpiring","userId":"..."} {"type":"presenceResult","userId":"...","success":true|false,"error":"..."} {"type":"error","userId":"...","message":"..."} This is also sent for messages the daemon rejects, like bad JSON, a missing field or an unknown type.

In any case the connection gets dropped, it returns this:

{"type":"invalidSession","userId":"...","error":"...","errorDetail":0}

Usually the case of an expired token, or network problem.

The session is removed afterwards, so send a new link to reconnect.

## Heads up

The SDK lib uses the dependencies X11, PulseAudio and ALSA, these are not required for it to function and removing them lifts deadweight from each connection. LibPulse is still required as expected.

Discordpp is a single header lib and only gets compiled once, in whatever file defines DISCORDPP_IMPLEMENTATION before including it.

The callback Discord provides is shared across every connection in the process, not individually, so you only need to start it once.

In the event that the process gets killed instead of shutting down properly, the presence can still persist for a while, implement disconnect measures into your backend where necessary.

Each connected user costs on average 4-5mb of memory, the first may cost a bit more due to daemon initialization.

Presence buttons only display for other users on Discord, this is a limitation of how Discord handles presence on their clients.

An IPC client that stops reading is disconnected once about 1MB of events have built up, and a single line over 64KB gets the client disconnected aswell.
