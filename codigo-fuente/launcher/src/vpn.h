#pragma once

#include <atomic>
#include <functional>
#include <string>
#include <thread>

// Radmin VPN puts computers that are far apart in the same network. It has no way to create or join a network from
// outside its own window, so the launcher installs it, tells which step is missing and gives the data to paste there.
namespace vpn {

enum class State { Missing, Off, NoNetwork, Ready };

State state();
bool open();
bool is_radmin(const std::string& ip);
// Any program of this kind that gives its own addresses: Radmin VPN, Hamachi or Tailscale.
bool is_vpn(const std::string& ip);

struct Network {
    std::string name;
    std::string password;
};

Network new_network();

enum class Progress { Idle, Downloading, Installing, Cancelled, Failed };

class Installer {
public:
    ~Installer();

    void start(std::function<void()> wake);
    Progress progress() const;
    bool running() const;

private:
    void run();

    std::function<void()> wake_;
    std::thread thread_;
    std::atomic<Progress> progress_{Progress::Idle};
    std::atomic<bool> cancelled_{false};
};

}
