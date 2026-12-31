#include "wp/netplay.h"

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#ifdef WP_SDL_PLATFORM
#include <SDL3/SDL.h>
#endif

#include "wp/build_info.h"
#include "wp/crypto.h"
#include "wp/determinism.h"
#include "wp/dsp.h"
#include "wp/log.h"
#include "wp/online_profile.h"
#include "wp/real_wiimote.h"
#include "wp/vclock.h"

namespace wp::netplay {

namespace {

#ifdef _WIN32
using SocketHandle = SOCKET;
constexpr SocketHandle kNoSocket = INVALID_SOCKET;
#else
using SocketHandle = int;
constexpr SocketHandle kNoSocket = -1;
#endif

using Clock = std::chrono::steady_clock;

constexpr uint32_t kMagic = 0x504E5057;
constexpr uint8_t kVersion = 8;
constexpr uint8_t kHello = 1;
constexpr uint8_t kInput = 2;
constexpr uint8_t kGoodbye = 3;
constexpr size_t kHeaderSize = 8;
constexpr size_t kMaxFrames = 24;
constexpr size_t kHelloSize = 93;
constexpr size_t kMaxPacket = 512;
constexpr size_t kDatagramOverhead = 28;  // IP and UDP
constexpr uint32_t kPacketsPerSecond = 3000;
constexpr size_t kMaxHashes = 2;
constexpr uint32_t kWindow = 256;
constexpr uint32_t kHashEvery = 120;
constexpr size_t kMaxPlayers = 4;
constexpr auto kHelloEvery = std::chrono::milliseconds(100);
constexpr auto kHandshakeTimeout = std::chrono::seconds(120);
constexpr auto kPeerTimeout = std::chrono::seconds(30);
// The network thread of a game sends all the time, also while the game loads: silence means that it is gone.
constexpr auto kSilence = std::chrono::seconds(10);
constexpr int kGoodbyes = 6;
constexpr auto kGoodbyeEvery = std::chrono::milliseconds(15);

// The input delay follows the network. An input is for a fixed frame, so each player may send more or fewer frames ahead
// at any moment and the match stays the same. A computer that looks for wireless networks loses its connection for 100 to
// 200 ms several times in a row: with a longer delay only the first of them stops the game. The delay goes up at once and
// comes back soon, because the player notices it. That of the room is only the first one: a good network needs less.
constexpr uint32_t kMinDelay = 2;
constexpr uint32_t kMaxDelay = 12;
constexpr double kFrameMs = 1000.0 / 60.0;
constexpr double kDelayMarginMs = 8.0;
constexpr auto kDelayHold = std::chrono::seconds(3);
constexpr auto kDelayStep = std::chrono::milliseconds(100);
constexpr auto kCalmHold = std::chrono::seconds(10);  // before going below the delay of the room

// The computer that runs ahead always waits for the inputs of the other, and has no margin left. It slows down a little
// until both are at the same point.
constexpr double kAheadMs = 2.0;
constexpr double kMostSlowdown = 0.01;
constexpr double kNoLead = 1e9;

// What has no answer yet is sent again and again, in case it was lost. How often depends on how long the answers take: a
// VPN or a phone may let little through, and sending a lot when it is slow only makes its queue, and the wait, longer.
constexpr double kResendShare = 0.25;
constexpr double kFastestResendMs = 4.0;
constexpr double kSlowestResendMs = 50.0;
// Above this an answer waits a little for the inputs of the next frame, and goes with them.
constexpr double kNearMs = 25.0;
constexpr double kAnswerSpacingMs = 12.0;
constexpr auto kBaseWindow = std::chrono::seconds(5);
constexpr double kNoBase = 1e9;

struct Sent {
    frame_input::Packed input;
    Clock::time_point time;
};
struct Peer {
    sockaddr_in address{};
    bool has_keys = false;
    uint8_t public_key[crypto::kKeySize] = {};
    uint8_t nonce[16] = {};
    crypto::Channel channel;
    int64_t window_second = 0;
    uint32_t window_count = 0;
    uint32_t rejected = 0;
    bool seen = false;
    bool saw_us = false;
    uint32_t have_until = 0;
    uint32_t acked = 0;
    uint32_t verified_until = 0;
    Clock::time_point heard{};
    double answer_ms = 0.0;  // how long the answers take, smoothed
    // The quickest answer of this window and of the last one: the distance to the other computer without any queue.
    double base_ms = kNoBase;
    double last_base_ms = kNoBase;
    // Frames that this computer is ahead of the other, latency included: the least of this second and of the last one, and
    // the same seen from the other side. Half of the difference is the real lead.
    double lead = kNoLead;
    double last_lead = kNoLead;
    double their_lead = kNoLead;
    std::map<uint32_t, frame_input::Packed> inputs;
    std::map<uint32_t, uint64_t> hashes;
};

struct Delayed {
    Clock::time_point due;
    sockaddr_in address{};
    std::vector<uint8_t> packet;
};

struct State {
    std::mutex lock;
    int loss_percent = 0;
    int latency_ms = 0;
    int jitter_ms = 0;
    std::vector<Delayed> delayed;
    std::mt19937 random{12345};
    bool configured = false;
    std::atomic<bool> active{false};
    std::atomic<bool> running{false};
    uint32_t slot = 0;
    uint32_t players = 2;
    uint32_t delay = 0;
    uint64_t fingerprint = 0;
    uint8_t room_key[crypto::kKeySize] = {};
    uint8_t hello_key[crypto::kKeySize] = {};
    uint8_t secret_key[crypto::kKeySize] = {};
    uint8_t public_key[crypto::kKeySize] = {};
    uint8_t nonce[16] = {};
    SocketHandle socket = kNoSocket;
    Peer peers[kMaxPlayers];
    std::map<uint32_t, Sent> sent;
    std::condition_variable arrived;
    bool answer = false;  // new inputs came, and their player should know at once: it measures the network with this
    // The delay in use, and the slowest answer since it was last looked at.
    uint32_t current_delay = 0;
    uint64_t frame = 0;
    Clock::time_point frame_time{};
    double ahead_ms = 0.0;
    std::atomic<int64_t> slowdown_ns{0};
    double slowest_ms = 0.0;
    double needed_ms = 0.0;  // the same, less the way back, which does not hold up the game
    Clock::time_point next_base{};
    Clock::time_point last_send{};
    Clock::time_point lower_at{};
    // WP_NET_BURST=<every s>,<length s>,<ms>: for tests, stops the sending like a search for wireless networks does.
    double burst[3] = {};
    // WP_NET_KBPS: for tests, a connection that lets this much through and makes the rest wait in a queue, like a VPN does.
    int kbps = 0;
    Clock::time_point link_free{};
    uint64_t sent_packets = 0;
    uint64_t sent_bytes = 0;
    Clock::time_point started = Clock::now();
    // Statistics of the last second.
    Clock::time_point report_at{};
    double waited_ms = 0.0;
    double longest_ms = 0.0;
    double worst_answer_ms = 0.0;
    std::map<uint32_t, uint64_t> local_hashes;
    uint64_t partial_hash = determinism::kStateSeed;
    uint32_t verified = 0;
    std::thread thread;
};

State& state() {
    static State value;
    return value;
}

uint64_t fnv(const char* text) {
    uint64_t hash = 0xCBF29CE484222325ull;
    for (; *text; text++) {
        hash ^= static_cast<uint8_t>(*text);
        hash *= 0x100000001B3ull;
    }
    return hash;
}

[[noreturn]] void stop(int code, const char* format, ...) {
    char message[256];
    va_list arguments;
    va_start(arguments, format);
    std::vsnprintf(message, sizeof message, format, arguments);
    va_end(arguments);
    log::write("net", "%s", message);
    std::fprintf(stderr, "%s\n", message);
    std::fflush(stderr);
    if (std::getenv("WP_NET_SHOW_ERRORS") && !std::getenv("WP_HEADLESS")) {
#ifdef _WIN32
        MessageBoxA(nullptr, message, "Wii Party Recomp LAN match", MB_OK | MB_ICONERROR);
#elif defined(WP_SDL_PLATFORM)
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Wii Party Recomp LAN match", message, nullptr);
#endif
    }
    wp::log::flush();
    std::_Exit(code);
}

// The match is over for a reason that is not a fault of this game. The launcher reads the exit code.
[[noreturn]] void end_match(int code, const char* reason, uint32_t slot) {
    log::write("net", "the match is over: slot %u %s", slot, reason);
    real_wiimote::turn_off();
    wp::log::flush();
    std::_Exit(code);
}

void put8(std::vector<uint8_t>& out, uint8_t value) {
    out.push_back(value);
}

void put32(std::vector<uint8_t>& out, uint32_t value) {
    for (int i = 0; i < 4; i++) {
        out.push_back(static_cast<uint8_t>(value >> (8 * i)));
    }
}

void put64(std::vector<uint8_t>& out, uint64_t value) {
    for (int i = 0; i < 8; i++) {
        out.push_back(static_cast<uint8_t>(value >> (8 * i)));
    }
}

struct Reader {
    const uint8_t* data;
    size_t size;
    size_t at = 0;
    bool ok = true;

    uint8_t get8() {
        if (at + 1 > size) {
            ok = false;
            return 0;
        }
        return data[at++];
    }
    uint32_t get32() {
        if (at + 4 > size) {
            ok = false;
            return 0;
        }
        uint32_t value = 0;
        for (int i = 0; i < 4; i++) {
            value |= static_cast<uint32_t>(data[at + i]) << (8 * i);
        }
        at += 4;
        return value;
    }
    uint64_t get64() {
        if (at + 8 > size) {
            ok = false;
            return 0;
        }
        uint64_t value = 0;
        for (int i = 0; i < 8; i++) {
            value |= static_cast<uint64_t>(data[at + i]) << (8 * i);
        }
        at += 8;
        return value;
    }
    bool get(uint8_t* out, size_t count) {
        if (at + count > size) {
            ok = false;
            return false;
        }
        std::memcpy(out, data + at, count);
        at += count;
        return true;
    }
};

// The frame of this computer now, with its fraction.
double position(const State& s) {
    const double part = std::chrono::duration<double, std::milli>(Clock::now() - s.frame_time).count() / kFrameMs;
    return static_cast<double>(s.frame) + std::min(part, 1.0);
}

double since(Clock::time_point time) {
    return std::chrono::duration<double, std::milli>(Clock::now() - time).count();
}

// How long ago the oldest input that this player has not answered was sent.
double unanswered_ms(const State& s, const Peer& peer) {
    auto oldest = s.sent.lower_bound(peer.acked + 1);
    return oldest == s.sent.end() ? 0.0 : since(oldest->second.time);
}

// Both ways are taken to last the same. If they do not, compare_leads moves the games until each has the same margin.
double way_back_ms(const Peer& peer) {
    const double base = std::min(peer.base_ms, peer.last_base_ms);
    return base == kNoBase ? 0.0 : base / 2.0;
}

double connection_ms(const State& s) {
    double slowest = 0.0;
    for (uint32_t p = 0; p < s.players; p++) {
        if (p != s.slot) {
            slowest = std::max({slowest, s.peers[p].answer_ms, unanswered_ms(s, s.peers[p])});
        }
    }
    return slowest;
}

bool time_to_send(const State& s) {
    const double connection = connection_ms(s);
    double spacing = std::clamp(connection * kResendShare, kFastestResendMs, kSlowestResendMs);
    if (s.answer) {
        spacing = connection < kNearMs ? 0.0 : std::min(spacing, kAnswerSpacingMs);
    }
    return since(s.last_send) >= spacing;
}

void header(std::vector<uint8_t>& out, uint8_t type) {
    State& s = state();
    put32(out, kMagic);
    put8(out, kVersion);
    put8(out, type);
    put8(out, static_cast<uint8_t>(s.slot));
    put8(out, static_cast<uint8_t>(s.players));
}

void send_to(const Peer& peer, const std::vector<uint8_t>& packet) {
    State& s = state();
    if (s.loss_percent > 0 && static_cast<int>(s.random() % 100) < s.loss_percent) {
        return;
    }
    s.sent_packets++;
    s.sent_bytes += packet.size() + kDatagramOverhead;
    double held_ms = 0.0;
    if (s.kbps > 0) {
        const Clock::time_point now = Clock::now();
        s.link_free = std::max(s.link_free, now) + std::chrono::microseconds((packet.size() + kDatagramOverhead) * 8000 / static_cast<size_t>(s.kbps));
        held_ms = std::chrono::duration<double, std::milli>(s.link_free - now).count();
    }
    if (s.burst[0] > 0.0) {
        const double now_ms = std::chrono::duration<double, std::milli>(Clock::now() - s.started).count();
        if (std::fmod(now_ms, s.burst[0] * 1000.0) < s.burst[1] * 1000.0) {
            held_ms += std::max(0.0, s.burst[2] - std::fmod(now_ms, s.burst[2] + 40.0));
        }
    }
    if (s.latency_ms > 0 || s.jitter_ms > 0 || held_ms > 0.0) {
        Delayed item;
        item.due = Clock::now() + std::chrono::milliseconds(static_cast<int>(held_ms) + s.latency_ms + (s.jitter_ms > 0 ? static_cast<int>(s.random() % (s.jitter_ms + 1)) : 0));
        item.address = peer.address;
        item.packet = packet;
        s.delayed.push_back(std::move(item));
        return;
    }
    sendto(s.socket, reinterpret_cast<const char*>(packet.data()), static_cast<int>(packet.size()), 0, reinterpret_cast<const sockaddr*>(&peer.address), sizeof peer.address);
}

bool same_address(const sockaddr_in& a, const sockaddr_in& b) {
    return a.sin_addr.s_addr == b.sin_addr.s_addr && a.sin_port == b.sin_port;
}

bool address_known(const Peer& peer) {
    return peer.address.sin_port != 0;
}

void check_hashes(State& s) {
    for (uint32_t p = 0; p < s.players; p++) {
        if (p == s.slot) {
            continue;
        }
        Peer& peer = s.peers[p];
        for (auto it = peer.hashes.begin(); it != peer.hashes.end();) {
            auto local = s.local_hashes.find(it->first);
            if (local == s.local_hashes.end()) {
                ++it;
                continue;
            }
            if (local->second != it->second) {
                stop(3, "netplay: the games diverged at frame %u (slot %u hash %016llx, slot %u hash %016llx)", it->first, s.slot,
                     static_cast<unsigned long long>(local->second), p, static_cast<unsigned long long>(it->second));
            }
            s.verified++;
            peer.verified_until = std::max(peer.verified_until, it->first);
            if (s.verified == 1 || s.verified % 10 == 0) {
                log::write("net", "state hash agrees with slot %u at frame %u (%u checks)", p, it->first, s.verified);
            }
            it = peer.hashes.erase(it);
        }
    }
    while (s.local_hashes.size() > 32) {
        s.local_hashes.erase(s.local_hashes.begin());
    }
}

bool derive_pair(State& s, uint32_t slot, Peer& peer, const uint8_t* pub, const uint8_t* nonce) {
    uint8_t shared[crypto::kKeySize];
    if (!crypto::exchange(s.secret_key, pub, shared)) {
        return false;
    }
    bool mine_first = s.slot < slot;
    const uint8_t* first_pub = mine_first ? s.public_key : pub;
    const uint8_t* first_nonce = mine_first ? s.nonce : nonce;
    const uint8_t* second_pub = mine_first ? pub : s.public_key;
    const uint8_t* second_nonce = mine_first ? nonce : s.nonce;
    std::vector<uint8_t> data;
    const char label[] = "wpnp v2 pair key";
    data.insert(data.end(), label, label + sizeof label - 1);
    put8(data, static_cast<uint8_t>(std::min(s.slot, slot)));
    put8(data, static_cast<uint8_t>(std::max(s.slot, slot)));
    data.insert(data.end(), first_pub, first_pub + crypto::kKeySize);
    data.insert(data.end(), first_nonce, first_nonce + 16);
    data.insert(data.end(), second_pub, second_pub + crypto::kKeySize);
    data.insert(data.end(), second_nonce, second_nonce + 16);
    data.insert(data.end(), shared, shared + crypto::kKeySize);
    crypto::Channel fresh;
    crypto::keyed_hash(s.room_key, data.data(), data.size(), fresh.key, crypto::kKeySize);
    fresh.send_id = static_cast<uint8_t>(s.slot);
    fresh.ready = true;
    peer.channel = fresh;
    std::memcpy(peer.public_key, pub, crypto::kKeySize);
    std::memcpy(peer.nonce, nonce, 16);
    peer.has_keys = true;
    crypto::wipe(shared, sizeof shared);
    crypto::wipe(data.data(), data.size());
    crypto::wipe(fresh.key, sizeof fresh.key);
    return true;
}

void handle(State& s, const uint8_t* data, size_t size, const sockaddr_in& from) {
    if (size < kHeaderSize || size > kMaxPacket) {
        return;
    }
    Reader r{data, size};
    if (r.get32() != kMagic || r.get8() != kVersion) {
        return;
    }
    uint8_t type = r.get8();
    uint8_t slot = r.get8();
    uint8_t players = r.get8();
    if (!r.ok || slot >= s.players || slot == s.slot || players != s.players) {
        return;
    }
    Peer& peer = s.peers[slot];
    bool learn = !address_known(peer);
    if (learn) {
        uint8_t expected[16];
        if (type != kHello || size != kHelloSize) {
            return;
        }
        crypto::keyed_hash(s.hello_key, data, size - 16, expected, 16);
        if (!crypto::equal16(expected, data + size - 16)) {
            return;
        }
        peer.address = from;
        log::write("net", "slot %u joined the room", slot);
    } else if (!same_address(from, peer.address)) {
        return;
    }
    int64_t second = std::chrono::duration_cast<std::chrono::seconds>(Clock::now().time_since_epoch()).count();
    if (second != peer.window_second) {
        peer.window_second = second;
        peer.window_count = 0;
    }
    if (++peer.window_count > kPacketsPerSecond) {
        return;
    }
    if (type == kHello) {
        if (size != kHelloSize) {
            return;
        }
        uint8_t expected[16];
        crypto::keyed_hash(s.hello_key, data, size - 16, expected, 16);
        if (!crypto::equal16(expected, data + size - 16)) {
            if (peer.rejected++ < 3) {
                log::write("net", "a packet claiming to be slot %u did not pass the room check and was dropped", slot);
            }
            return;
        }
        uint8_t pub[crypto::kKeySize];
        uint8_t nonce[16];
        r.get(pub, sizeof pub);
        r.get(nonce, sizeof nonce);
        uint64_t fingerprint = r.get64();
        uint8_t flags = r.get8();
        uint8_t delay = r.get8();
        uint8_t language = r.get8();
        uint8_t pal60 = r.get8();
        uint8_t widescreen = r.get8();
        uint64_t disc = r.get64();
        if (!r.ok) {
            return;
        }
        const online::Profile& mine = online::profile();
        if (fingerprint != s.fingerprint || delay != s.delay) {
            stop(2, "netplay: slot %u runs a different build or input delay", slot);
        }
        if (language != mine.language) {
            stop(2, "netplay: slot %u uses the language %s and this instance %s", slot, online::language_name(language), online::language_name(mine.language));
        }
        if (pal60 != mine.pal60 || widescreen != mine.widescreen) {
            stop(2, "netplay: slot %u uses a different video mode (pal60 %u, widescreen %u)", slot, pal60, widescreen);
        }
        if (disc != mine.disc) {
            stop(2, "netplay: slot %u has a different disc version or different disc files", slot);
        }
        bool changed = !peer.has_keys || (!s.active && (std::memcmp(pub, peer.public_key, sizeof pub) != 0 || std::memcmp(nonce, peer.nonce, sizeof nonce) != 0));
        if (changed && !derive_pair(s, slot, peer, pub, nonce)) {
            return;
        }
        if (!peer.has_keys) {
            return;
        }
        peer.seen = true;
        peer.heard = Clock::now();
        if ((flags & 1) && std::memcmp(pub, peer.public_key, sizeof pub) == 0) {
            peer.saw_us = true;
        }
        return;
    }
    if ((type != kInput && type != kGoodbye) || !peer.has_keys) {
        return;
    }
    uint8_t plain[kMaxPacket];
    size_t plain_size = 0;
    if (!crypto::open(peer.channel, slot, data, kHeaderSize, data + kHeaderSize, size - kHeaderSize, plain, plain_size)) {
        if (peer.rejected++ < 3) {
            log::write("net", "a packet from slot %u failed its authentication or was a repeat and was dropped", slot);
        }
        return;
    }
    peer.heard = Clock::now();
    if (type == kGoodbye) {
        end_match(kExitPlayerLeft, "closed the game", slot);
    }
    Reader body{plain, plain_size};
    uint32_t ack = body.get32();
    uint32_t first = body.get32();
    uint8_t count = body.get8();
    if (!body.ok || count > kMaxFrames) {
        return;
    }
    std::vector<frame_input::Packed> frames(count);
    for (uint8_t i = 0; i < count; i++) {
        if (!body.get(frames[i].bytes, frame_input::kPackedSize)) {
            return;
        }
    }
    uint8_t hash_count = body.get8();
    if (!body.ok || hash_count > kMaxHashes) {
        return;
    }
    uint32_t hash_frames[kMaxHashes];
    uint64_t hash_values[kMaxHashes];
    for (uint8_t i = 0; i < hash_count; i++) {
        hash_frames[i] = body.get32();
        hash_values[i] = body.get64();
    }
    const uint32_t their_position = body.get32();
    const uint32_t their_lead = body.get32();
    if (!body.ok) {
        return;
    }
    if (their_position != 0 && s.frame != 0) {
        peer.lead = std::min(peer.lead, position(s) - their_position / 256.0);
        peer.their_lead = their_lead == UINT32_MAX ? kNoLead : static_cast<int32_t>(their_lead) / 256.0;
    }
    peer.seen = true;
    peer.saw_us = true;
    if (ack > peer.acked) {
        // The first of the frames that were missing is the one that took longest.
        if (auto first_new = s.sent.lower_bound(peer.acked + 1); first_new != s.sent.end() && first_new->first <= ack) {
            const double answer = since(first_new->second.time);
            s.slowest_ms = std::max(s.slowest_ms, answer);
            s.needed_ms = std::max(s.needed_ms, answer - way_back_ms(peer));
        }
        if (auto newest = s.sent.find(ack); newest != s.sent.end()) {
            const double answer = since(newest->second.time);
            peer.answer_ms = peer.answer_ms == 0.0 ? answer : peer.answer_ms + (answer - peer.answer_ms) / 8.0;
            peer.base_ms = std::min(peer.base_ms, answer);
        }
        peer.acked = ack;
    }
    const uint32_t had_until = peer.have_until;
    for (uint8_t i = 0; i < count; i++) {
        uint32_t frame = first + i;
        if (frame <= peer.have_until || frame > peer.have_until + kWindow) {
            continue;
        }
        frames[i].bytes[14] |= 0x80;
        peer.inputs[frame] = frames[i];
    }
    while (peer.inputs.count(peer.have_until + 1)) {
        peer.have_until++;
    }
    if (peer.have_until != had_until) {
        s.arrived.notify_all();
        s.answer = true;
    }
    while (peer.inputs.size() > 512) {
        peer.inputs.erase(peer.inputs.begin());
    }
    for (uint8_t i = 0; i < hash_count; i++) {
        if (hash_frames[i] > peer.verified_until) {
            peer.hashes[hash_frames[i]] = hash_values[i];
        }
    }
    while (peer.hashes.size() > 32) {
        peer.hashes.erase(peer.hashes.begin());
    }
    check_hashes(s);
}

void send_hello(State& s) {
    for (uint32_t p = 0; p < s.players; p++) {
        if (p == s.slot || !address_known(s.peers[p])) {
            continue;
        }
        std::vector<uint8_t> packet;
        header(packet, kHello);
        packet.insert(packet.end(), s.public_key, s.public_key + crypto::kKeySize);
        packet.insert(packet.end(), s.nonce, s.nonce + 16);
        put64(packet, s.fingerprint);
        put8(packet, s.peers[p].seen ? 1 : 0);
        put8(packet, static_cast<uint8_t>(s.delay));
        const online::Profile& mine = online::profile();
        put8(packet, mine.language);
        put8(packet, mine.pal60);
        put8(packet, mine.widescreen);
        put64(packet, mine.disc);
        uint8_t mac[16];
        crypto::keyed_hash(s.hello_key, packet.data(), packet.size(), mac, 16);
        packet.insert(packet.end(), mac, mac + 16);
        send_to(s.peers[p], packet);
    }
}

void send_inputs(State& s) {
    s.last_send = Clock::now();
    s.answer = false;
    uint32_t minimum_ack = UINT32_MAX;
    for (uint32_t p = 0; p < s.players; p++) {
        if (p == s.slot) {
            continue;
        }
        Peer& peer = s.peers[p];
        if (!peer.has_keys || !address_known(peer)) {
            continue;
        }
        minimum_ack = std::min(minimum_ack, peer.acked);
        std::vector<uint8_t> body;
        put32(body, peer.have_until);
        uint32_t first = std::max(peer.acked + 1, s.delay + 1);
        auto it = s.sent.lower_bound(first);
        uint32_t count = 0;
        for (auto scan = it; scan != s.sent.end() && count < kMaxFrames && scan->first == first + count; ++scan) {
            count++;
        }
        put32(body, first);
        put8(body, static_cast<uint8_t>(count));
        for (uint32_t i = 0; i < count; i++, ++it) {
            for (size_t b = 0; b < frame_input::kPackedSize; b++) {
                put8(body, it->second.input.bytes[b]);
            }
        }
        size_t hashes = std::min(kMaxHashes, s.local_hashes.size());
        put8(body, static_cast<uint8_t>(hashes));
        auto hash_it = s.local_hashes.end();
        for (size_t i = 0; i < hashes; i++) {
            --hash_it;
        }
        for (size_t i = 0; i < hashes; i++, ++hash_it) {
            put32(body, hash_it->first);
            put64(body, hash_it->second);
        }
        put32(body, s.frame == 0 ? 0 : static_cast<uint32_t>(position(s) * 256.0));
        put32(body, peer.last_lead == kNoLead ? UINT32_MAX : static_cast<uint32_t>(static_cast<int32_t>(peer.last_lead * 256.0)));
        std::vector<uint8_t> packet;
        header(packet, kInput);
        uint8_t sealed[kMaxPacket];
        size_t sealed_size = crypto::seal(peer.channel, packet.data(), kHeaderSize, body.data(), body.size(), sealed);
        packet.insert(packet.end(), sealed, sealed + sealed_size);
        send_to(peer, packet);
    }
    if (minimum_ack != UINT32_MAX) {
        while (!s.sent.empty() && s.sent.begin()->first + 8 < minimum_ack) {
            s.sent.erase(s.sent.begin());
        }
    }
}

void send_goodbye(State& s) {
    for (uint32_t p = 0; p < s.players; p++) {
        Peer& peer = s.peers[p];
        if (p == s.slot || !peer.has_keys || !address_known(peer)) {
            continue;
        }
        const uint8_t body[1] = {0};
        std::vector<uint8_t> packet;
        header(packet, kGoodbye);
        uint8_t sealed[kMaxPacket];
        const size_t sealed_size = crypto::seal(peer.channel, packet.data(), kHeaderSize, body, sizeof body, sealed);
        packet.insert(packet.end(), sealed, sealed + sealed_size);
        send_to(peer, packet);
    }
}

void check_silence(const State& s) {
    for (uint32_t p = 0; p < s.players; p++) {
        if (p != s.slot && Clock::now() - s.peers[p].heard > kSilence) {
            end_match(kExitConnectionLost, "sent nothing for 10 seconds", p);
        }
    }
}

// The waits of a few milliseconds of this thread last up to 16 with the usual timer of Windows.
void use_fine_timer() {
#ifdef _WIN32
    if (HMODULE library = LoadLibraryW(L"winmm.dll")) {
        using Begin = UINT(WINAPI*)(UINT);
        if (auto begin = reinterpret_cast<Begin>(reinterpret_cast<void*>(GetProcAddress(library, "timeBeginPeriod")))) {
            begin(1);
        }
    }
#endif
}

void run() {
    use_fine_timer();
    State& s = state();
    auto next_hello = Clock::now();
    uint8_t buffer[1500];
    while (s.running) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(s.socket, &readable);
        timeval wait{0, 2000};
        int ready = select(static_cast<int>(s.socket) + 1, &readable, nullptr, nullptr, &wait);
        if (ready > 0) {
            sockaddr_in from{};
            int length = sizeof from;
#ifdef _WIN32
            int received = recvfrom(s.socket, reinterpret_cast<char*>(buffer), sizeof buffer, 0, reinterpret_cast<sockaddr*>(&from), &length);
#else
            socklen_t from_length = sizeof from;
            int received = static_cast<int>(recvfrom(s.socket, buffer, sizeof buffer, 0, reinterpret_cast<sockaddr*>(&from), &from_length));
            (void)length;
#endif
            if (received > 0) {
                std::lock_guard<std::mutex> hold(s.lock);
                handle(s, buffer, static_cast<size_t>(received), from);
                if (s.active && s.answer && time_to_send(s)) {
                    send_inputs(s);
                }
            }
        }
        auto now = Clock::now();
        std::lock_guard<std::mutex> hold(s.lock);
        for (size_t i = 0; i < s.delayed.size();) {
            if (s.delayed[i].due <= now) {
                sendto(s.socket, reinterpret_cast<const char*>(s.delayed[i].packet.data()), static_cast<int>(s.delayed[i].packet.size()), 0,
                       reinterpret_cast<const sockaddr*>(&s.delayed[i].address), sizeof s.delayed[i].address);
                s.delayed.erase(s.delayed.begin() + static_cast<std::ptrdiff_t>(i));
            } else {
                i++;
            }
        }
        if (now >= next_hello) {
            next_hello = now + kHelloEvery;
            send_hello(s);
        }
        if (s.active && time_to_send(s)) {
            send_inputs(s);
        }
        if (s.active) {
            check_silence(s);
        }
        check_hashes(s);
    }
}

bool parse_address(const std::string& text, sockaddr_in& out) {
    size_t colon = text.rfind(':');
    if (colon == std::string::npos) {
        return false;
    }
    std::string host = text.substr(0, colon);
    int port = std::atoi(text.c_str() + colon + 1);
    if (port == 0 && host == "0.0.0.0") {
        out = sockaddr_in{};
        out.sin_family = AF_INET;
        return true;
    }
    if (port <= 0 || port > 65535) {
        return false;
    }
    out = sockaddr_in{};
    out.sin_family = AF_INET;
    out.sin_port = htons(static_cast<uint16_t>(port));
    return inet_pton(AF_INET, host.c_str(), &out.sin_addr) == 1;
}

}

bool configured() {
    static const bool value = [] {
        return std::getenv("WP_NET_ADDRS") != nullptr && vclock::deterministic();
    }();
    return value;
}

bool active() {
    return state().active;
}

uint32_t slot() {
    return state().slot;
}

uint32_t players() {
    return state().players;
}

void start() {
    State& s = state();
    if (!configured() || s.running) {
        return;
    }
    const char* slot_text = std::getenv("WP_NET_SLOT");
    s.slot = slot_text ? static_cast<uint32_t>(std::atoi(slot_text)) : 0;
    s.delay = frame_input::delay();
    s.fingerprint = fnv(build_info::fingerprint());
    if (!crypto::parse_secret(std::getenv("WP_NET_SECRET"), s.room_key)) {
        stop(2, "netplay: WP_NET_SECRET must be 64 hexadecimal characters (the 32 byte secret of the room)");
    }
    const char hello_label[] = "wpnp v2 hello mac";
    crypto::keyed_hash(s.room_key, reinterpret_cast<const uint8_t*>(hello_label), sizeof hello_label - 1, s.hello_key, crypto::kKeySize);
    crypto::exchange_key_pair(s.secret_key, s.public_key);
    if (!crypto::random_bytes(s.nonce, sizeof s.nonce)) {
        stop(2, "netplay: the system random generator failed");
    }
    if (const char* text = std::getenv("WP_NET_LOSS")) {
        s.loss_percent = std::clamp(std::atoi(text), 0, 90);
    }
    if (const char* text = std::getenv("WP_NET_LATENCY_MS")) {
        s.latency_ms = std::clamp(std::atoi(text), 0, 2000);
    }
    if (const char* text = std::getenv("WP_NET_JITTER_MS")) {
        s.jitter_ms = std::clamp(std::atoi(text), 0, 2000);
    }
    if (const char* text = std::getenv("WP_NET_BURST")) {
        std::sscanf(text, "%lf,%lf,%lf", &s.burst[0], &s.burst[1], &s.burst[2]);
    }
    if (const char* text = std::getenv("WP_NET_KBPS")) {
        s.kbps = std::max(0, std::atoi(text));
    }
    s.current_delay = s.delay;
    s.random.seed(1000 + s.slot);
    std::vector<std::string> addresses;
    std::string list = std::getenv("WP_NET_ADDRS");
    for (size_t from = 0; from <= list.size();) {
        size_t comma = list.find(',', from);
        addresses.push_back(list.substr(from, comma == std::string::npos ? std::string::npos : comma - from));
        if (comma == std::string::npos) {
            break;
        }
        from = comma + 1;
    }
    if (addresses.size() < 2 || addresses.size() > kMaxPlayers || s.slot >= addresses.size()) {
        stop(2, "netplay: WP_NET_ADDRS must list 2 to 4 addresses and WP_NET_SLOT must be one of them");
    }
    s.players = static_cast<uint32_t>(addresses.size());
    for (uint32_t p = 0; p < s.players; p++) {
        if (!parse_address(addresses[p], s.peers[p].address)) {
            stop(2, "netplay: bad address '%s'", addresses[p].c_str());
        }
        s.peers[p].have_until = s.delay;
    }
#ifdef _WIN32
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
        stop(2, "netplay: the network could not be started");
    }
#endif
    s.socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s.socket == kNoSocket) {
        stop(2, "netplay: no socket");
    }
#ifdef _WIN32
    DWORD no_reset = FALSE;
    DWORD returned = 0;
    WSAIoctl(s.socket, _WSAIOW(IOC_VENDOR, 12), &no_reset, sizeof no_reset, nullptr, 0, &returned, nullptr, nullptr);
#endif
    sockaddr_in local = s.peers[s.slot].address;
    if (!std::getenv("WP_NET_BIND_LOCAL")) {
        local.sin_addr.s_addr = htonl(INADDR_ANY);
    }
    if (bind(s.socket, reinterpret_cast<sockaddr*>(&local), sizeof local) != 0) {
        stop(2, "netplay: cannot bind the port of slot %u", s.slot);
    }
    s.running = true;
    s.thread = std::thread(run);
    s.thread.detach();
    log::write("net", "slot %u of %u waiting for the other players", s.slot, s.players);
    auto started = Clock::now();
    while (true) {
        bool all = true;
        {
            std::lock_guard<std::mutex> hold(s.lock);
            for (uint32_t p = 0; p < s.players; p++) {
                if (p != s.slot && !(s.peers[p].seen && s.peers[p].saw_us)) {
                    all = false;
                }
            }
        }
        if (all) {
            break;
        }
        if (Clock::now() - started > kHandshakeTimeout) {
            stop(2, "netplay: the other players did not answer in two minutes");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    s.active = true;
    log::write("net", "all %u players connected, starting with an input delay of %u frames", s.players, s.delay);
}

void leave() {
    State& s = state();
    if (!s.running) {
        return;
    }
    for (int i = 0; i < kGoodbyes; i++) {
        {
            std::lock_guard<std::mutex> hold(s.lock);
            send_goodbye(s);
        }
        std::this_thread::sleep_for(kGoodbyeEvery);
    }
}

void publish(uint64_t frame, const frame_input::Packed& input) {
    State& s = state();
    std::lock_guard<std::mutex> hold(s.lock);
    s.sent[static_cast<uint32_t>(frame)] = {input, Clock::now()};
}

void send_now() {
    State& s = state();
    std::lock_guard<std::mutex> hold(s.lock);
    send_inputs(s);
}

std::chrono::nanoseconds slowdown() {
    return std::chrono::nanoseconds(state().slowdown_ns.load());
}

// Once per second.
void compare_leads(State& s) {
    s.ahead_ms = 0.0;
    for (uint32_t p = 0; p < s.players; p++) {
        Peer& peer = s.peers[p];
        if (p == s.slot) {
            continue;
        }
        peer.last_lead = std::exchange(peer.lead, kNoLead);
        if (peer.last_lead != kNoLead && peer.their_lead != kNoLead) {
            s.ahead_ms = std::max(s.ahead_ms, (peer.last_lead - peer.their_lead) / 2.0 * kFrameMs);
        }
    }
    const double each_frame = s.ahead_ms > kAheadMs ? std::min(s.ahead_ms / 60.0, kFrameMs * kMostSlowdown) : 0.0;
    s.slowdown_ns = static_cast<int64_t>(each_frame * 1e6);
}

uint32_t choose_delay(uint64_t frame) {
    State& s = state();
    std::lock_guard<std::mutex> hold(s.lock);
    const Clock::time_point now = Clock::now();
    s.frame = frame;
    s.frame_time = now;
    double slowest = std::exchange(s.slowest_ms, 0.0);
    double needed = std::exchange(s.needed_ms, 0.0);
    const bool new_window = now >= s.next_base;
    if (new_window) {
        s.next_base = now + kBaseWindow;
    }
    for (uint32_t p = 0; p < s.players; p++) {
        if (p == s.slot) {
            continue;
        }
        // An answer that has not come yet has already taken this long.
        Peer& peer = s.peers[p];
        const double waiting = unanswered_ms(s, peer);
        slowest = std::max(slowest, waiting);
        needed = std::max(needed, waiting - way_back_ms(peer));
        if (new_window) {
            peer.last_base_ms = std::exchange(peer.base_ms, kNoBase);
        }
    }
    s.worst_answer_ms = std::max(s.worst_answer_ms, slowest);
    // WP_NET_MAX_DELAY: the longest delay; the one of the room, or less, keeps it fixed.
    static const uint32_t longest = [] {
        const char* text = std::getenv("WP_NET_MAX_DELAY");
        return text ? std::min(static_cast<uint32_t>(std::strtoul(text, nullptr, 10)), kMaxDelay) : kMaxDelay;
    }();
    const uint32_t most = std::max(s.delay, longest);
    const uint32_t least = longest > s.delay ? std::min(s.delay, kMinDelay) : s.delay;
    const uint32_t wanted = std::clamp(static_cast<uint32_t>(std::min(1000.0, std::ceil((needed + kDelayMarginMs) / kFrameMs))), least, most);
    if (wanted > s.current_delay) {
        if (wanted > s.delay) {
            log::write("net", "input delay raised from %u to %u frames (an answer took %.0f ms)", s.current_delay, wanted, slowest);
        }
        s.current_delay = wanted;
    }
    const bool high = s.current_delay > s.delay;
    if (wanted == s.current_delay) {
        s.lower_at = now + (high ? Clock::duration(kDelayHold) : Clock::duration(kCalmHold));
    } else if (now >= s.lower_at) {
        s.current_delay--;
        s.lower_at = now + (s.current_delay > s.delay ? Clock::duration(kDelayStep) : Clock::duration(kCalmHold));
        if (high && s.current_delay == s.delay) {
            log::write("net", "input delay back to %u frames", s.delay);
        }
    }
    if (now >= s.report_at) {
        compare_leads(s);
        if (s.report_at != Clock::time_point{}) {
            log::write("net", "delay %u frames, slowest answer %.0f ms, waited %.0f ms for the other players, longest %.0f ms, ahead %.0f ms, sent %llu packets, %llu kbit", s.current_delay, s.worst_answer_ms, s.waited_ms, s.longest_ms, s.ahead_ms,
                       static_cast<unsigned long long>(s.sent_packets), static_cast<unsigned long long>(s.sent_bytes * 8 / 1000));
        }
        s.report_at = now + std::chrono::seconds(1);
        s.waited_ms = s.longest_ms = s.worst_answer_ms = 0.0;
        s.sent_packets = s.sent_bytes = 0;
    }
    return s.current_delay;
}

void wait_remote(uint64_t frame, uint32_t channel, frame_input::Packed& out) {
    State& s = state();
    if (frame <= s.delay) {
        out = frame_input::pack(input::Sample{});
        return;
    }
    auto started = Clock::now();
    std::unique_lock<std::mutex> hold(s.lock);
    while (true) {
        auto found = s.peers[channel].inputs.find(static_cast<uint32_t>(frame));
        if (found != s.peers[channel].inputs.end()) {
            out = found->second;
            break;
        }
        if (Clock::now() - started > kPeerTimeout) {
            stop(4, "netplay: slot %u sent nothing for frame %llu in 30 seconds", channel, static_cast<unsigned long long>(frame));
        }
        s.arrived.wait_for(hold, std::chrono::milliseconds(100));
    }
    const double waited = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
    s.waited_ms += waited;
    s.longest_ms = std::max(s.longest_ms, waited);
}

void frame_done(uint64_t frame) {
    State& s = state();
    if (!s.active) {
        return;
    }
    static_assert(determinism::kStateParts < kHashEvery);
    const uint32_t phase = static_cast<uint32_t>(frame % kHashEvery);
    if (phase != 0) {
        if (phase <= determinism::kStateParts) {
            dsp::settle();
            s.partial_hash = determinism::mix_state_part(s.partial_hash, phase - 1);
        }
        return;
    }
    const uint64_t hash = std::exchange(s.partial_hash, determinism::kStateSeed);
    std::lock_guard<std::mutex> hold(s.lock);
    s.local_hashes[static_cast<uint32_t>(frame)] = hash;
    check_hashes(s);
}

}
