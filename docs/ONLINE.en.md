# Online: technical documentation

**[Español](ONLINE.md)** · **[English](ONLINE.en.md)** · [Back to the front page](../README.md)

How network play works in Wii Party Compiled, for anyone who wants to understand, test or change it. It describes version 1.1 (2612-W24, network protocol 8).

The foundation of network play (synchronised match, encryption and rooms) comes from [Wii Party Recomp](https://github.com/arelkair/wiiparty-recomp), by Arel Kair and contributors. This version adds all the threads in network games, the automatic delay, send pacing for slow connections, real Wii Remotes, the end-of-match notice and the current Online page.

## In one minute

- **Every PC runs the same game at the same time** (lockstep). Only the controller inputs travel over the network, not the picture or the game state.
- **Players connect directly**, over UDP and IPv4. There is no central server and there are no accounts.
- **Playing over the internet needs a VPN**: the program does not get through routers by itself. The launcher helps you install Radmin VPN.
- **Everything is encrypted** with a key that travels in the invitation.
- **Every 120 frames the games compare their memory.** If it does not match, the match stops.

```mermaid
sequenceDiagram
    participant A as Host
    participant B as Guest
    A->>A: Create room (random key and invitation)
    A-->>B: Invitation, through a chat
    B->>A: TCP: join (version and port)
    A->>B: TCP: player list and settings
    Note over A,B: The host clicks Start match
    A->>B: TCP: Prepare / Acknowledge / Start
    Note over A,B: Each launcher opens its game
    A->>B: UDP: HELLO (keys, version and disc)
    B->>A: UDP: HELLO
    loop Every frame
        A->>B: UDP: INPUT (controllers)
        B->>A: UDP: INPUT (controllers)
    end
    A->>B: UDP: GOODBYE on closing
```

## Where things are

Paths inside `codigo-fuente/`.

| File | What it does |
| :--- | :--- |
| `engine/src/net/netplay.cpp` | UDP protocol, automatic delay, sync check and end of match |
| `engine/src/net/crypto.cpp` | Keys, encryption and protection against repeated packets |
| `engine/src/net/invite.cpp` | `WPI1-…` invitation code |
| `engine/src/input/frame_input.cpp` | Inputs fixed per frame and packed into 15 bytes |
| `engine/src/core/interrupts.cpp`, `vclock.cpp` | Virtual clock and frame pacing |
| `engine/src/gpu/gx.cpp`, `engine/src/audio/dsp.cpp` | Graphics and sound on other threads, with results at fixed times |
| `launcher/src/lan_lobby.cpp` | Rooms (TCP) |
| `launcher/src/app_lan.cpp` | Online page and match start |
| `launcher/src/vpn.cpp` | Radmin VPN status and installation |

## Why the games stay together

Each game must reach the same result from the same inputs. To get there, in network games:

- **Time is virtual.** The game does not read the PC clock, so a slower computer does not change what happens.
- **Each input belongs to a fixed frame.** If another player's input is missing, the game waits for it.
- **Threads deliver at fixed times.** Graphics and sound are computed in parallel, but the game always sees the result at the same virtual instant.
- **Everyone starts from scratch.** Each session uses an empty folder: no local Miis, saves or settings. Language and 50/60 Hz come from the room.
- **A real Wii Remote becomes ordinary input.** The game never talks to it directly.

If you change the engine, do not let anything the game can read depend on the real clock, thread order, system random numbers or each PC's settings.

## The room

- It uses TCP and, by default, port **41271**. The match then uses the same number over UDP. It lasts 30 minutes at most.
- It takes 2 to 4 players and requires the same launcher version on all of them.
- Messages: `Join`, `Roster`, `Prepare`, `Acknowledge`, `Start` and the refusals (`Full`, `Duplicate`, `Mismatch`, `Closed`).

The invitation is 45 bytes in Base32: kind, IPv4, port, language, 60 Hz, a 32-byte key and a 4-byte check. **Anyone who has it can join**, and it contains the host's address. The message that the launcher copies may also carry the name and password of the Radmin network.

## UDP protocol

All numbers are little-endian. 8-byte header: `WPNP`, version (8), type, player and number of players. No packet is larger than 512 bytes.

| Type | Contents |
| :--- | :--- |
| 1 `HELLO` | Public key (32), nonce (16), build fingerprint (8), flags, delay, language, 60 Hz, widescreen, disc fingerprint (8) and MAC (16). 93 bytes in total |
| 2 `INPUT` | Last frame received (4), first frame sent (4), count (1), up to 24 inputs of 15 bytes, up to 2 memory hashes (frame and 8 bytes) and the sender's position, used to even out the pace |
| 3 `GOODBYE` | This player is closing the game. Sent 6 times |

`INPUT` and `GOODBYE` are encrypted: counter (8), data and MAC (16).

**Encryption** ([Monocypher](https://monocypher.org/)): X25519 exchange with fresh keys for each match, derivation with BLAKE2b using the room key, and XChaCha20-Poly1305 on each packet. A 64-packet window drops repeats.

## Input delay

An input is sent several frames before it is used, so that it arrives in time. A longer margin copes better with interruptions but is more noticeable.

- It starts at the room's value (4 frames) and moves by itself between **2 and 12** (33-200 ms).
- It goes up at once when an answer is slow. It comes down after 3 calm seconds, one frame every 0.1 s.
- Each PC chooses its own. Sync is not affected, because each input already has its frame.
- The PC that runs ahead stretches its frames by up to 1% to even out.
- Anything unanswered is sent again every 4-50 ms, depending on how slow the connection is. This avoids flooding a VPN or a mobile network.

## Testing on a single PC

With the game installed, open two PowerShell windows in its folder (`%LOCALAPPDATA%\WiiPartyCompiled` unless you chose another). In the first one:

```powershell
$env:WP_DETERMINISTIC = '1'
$env:WP_NET_ADDRS     = '127.0.0.1:41371,127.0.0.1:41372'
$env:WP_NET_SECRET    = '0123456789abcdef' * 4   # for tests only
$env:WP_NET_BIND_LOCAL = '1'
$env:WP_LOG_FILE      = 'logs/net-0.log'
$env:WP_NET_SLOT      = '0'
.\bin\wiiparty.exe
```

In the second one, the same with `WP_NET_SLOT = '1'` and `logs/net-1.log`. The logs should show `state hash agrees` lines.

| Variable | What it is for |
| :--- | :--- |
| `WP_NET_ADDRS` | Everyone's `IPv4:port` addresses, in the same order (2 to 4) |
| `WP_NET_SLOT` | Which of them is this PC, starting at 0 |
| `WP_NET_SECRET` | Room key: 64 hexadecimal digits |
| `WP_NET_BIND_LOCAL` | `1` listens only on this PC's address from the list |
| `WP_NET_LANGUAGE`, `WP_NET_PAL60` | Language (`en de fr es it nl`) and 60 Hz (`1` or `0`) |
| `WP_INPUT_DELAY`, `WP_NET_MAX_DELAY` | Initial and maximum delay, in frames |
| `WP_NET_LATENCY_MS`, `WP_NET_JITTER_MS`, `WP_NET_LOSS` | Simulate latency, jitter and loss (%) |
| `WP_NET_KBPS` | Simulates a connection with that limit |
| `WP_NET_BURST` | Simulates interruptions: `<every s>,<length s>,<ms>` |
| `WP_GPU_THREAD`, `WP_RENDER_THREAD`, `WP_ONLINE_DSP` | `0` removes that thread, for comparison |
| `WP_TEST_VPN` | Launcher only: simulates `missing`, `off`, `network` or `ready` |

| Exit code | Meaning |
| :--- | :--- |
| 2 | Could not start: version, disc, settings or connection |
| 3 | The games diverged. Also the end of the time in a test with a limit |
| 4 | A player did not send a frame for 30 s |
| 20 | Another player closed the game |
| 21 | Connection lost: nothing received for 10 s |

If you change the packet format, or when something happens inside the game, raise `kVersion` in `netplay.cpp`.

## What has been tested and what has not

| Tested | Not tested yet |
| :--- | :--- |
| Real matches between two PCs at home, at 60 fps except while loading | Full matches with 3 and 4 players (the room was tested, with 4 launchers on one PC) |
| Two PCs over Radmin VPN, one on mobile data: 58-60 fps | Players in different cities or countries |
| A real Wii Remote during the match | More than one real Wii Remote per PC (network games use one) |
| Either of the two closing or dropping out | Installing Radmin VPN from the launcher on a PC without it |

**Known limits:** interruptions longer than 200 ms freeze the picture for a moment. You cannot rejoin a match in progress. Each player's Miis are not used.

## Ideas for contributing

- Internet play without a VPN (STUN, or a server that introduces the players).
- A delay that tolerates single spikes without going up.
- Each player's Miis.
- Tests with 3 and 4 players.

Measurements and decisions for each version are in [MEJORAS-WINDOWS.txt](../MEJORAS-WINDOWS.txt) (in Spanish), sections 12 and 14 to 21. If something fails, open an [issue](../../../issues) with the text from **Options → Create report**. Check it before posting, and do not paste your invitation.
