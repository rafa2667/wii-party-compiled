#include "app.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string_view>

#include "dialogs.h"
#include "layout.h"
#include "party.h"
#include "prefs.h"
#include "subprocess.h"
#include "texts.h"
#include "wp/discord_presence.h"
#include "wp/options.h"
#include "wp/settings.h"

namespace {

// Exit codes of the game: see netplay.h.
constexpr int kExitClosed = 0;
constexpr int kExitPlayerLeft = 20;
constexpr int kExitConnectionLost = 21;

// The game speaks fewer languages than the launcher, and more of others.
std::string_view default_match_language(const std::string& interface_language) {
    return interface_language == "es" || interface_language == "gl" ? "es" : "en";
}

// The last thing the game said about the network, for the faults that have no text of their own.
std::string last_network_message(const std::filesystem::path& log) {
    std::ifstream file(log, std::ios::binary);
    std::string line;
    std::string found;
    while (std::getline(file, line)) {
        const size_t at = line.find("netplay: ");
        if (at != std::string::npos) {
            found = line.substr(at + 9);
        }
    }
    while (!found.empty() && (found.back() == '\r' || found.back() == ' ')) {
        found.pop_back();
    }
    return found;
}

constexpr const char* kLanBuild = WP_LAUNCHER_VERSION " " WP_LAUNCHER_BUILD;

std::string adapter_label(const std::string& ip) {
    unsigned first = 0;
    unsigned second = 0;
    std::sscanf(ip.c_str(), "%u.%u", &first, &second);
    if (first == 100 && second >= 64 && second <= 127) {
        return ip + "  (Tailscale)";
    }
    if (first == 26) {
        return ip + "  (Radmin VPN)";
    }
    if (first == 25) {
        return ip + "  (Hamachi)";
    }
    if (first == 127) {
        return ip + "  " + texts().mp_this_pc;
    }
    if (first == 169 && second == 254) {
        return ip + "  " + texts().mp_link_local;
    }
    return ip;
}

template <typename Draw>
void field(float width, Draw draw) {
    const ui::Palette& p = ui::palette();
    ui::push_font(Font::Regular, ui::size::kBody);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(px(14), std::round((px(36) - ImGui::GetFontSize()) * 0.5f)));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, px(10));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, p.control);
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, p.control_hover);
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, p.control_active);
    ImGui::PushStyleColor(ImGuiCol_Text, p.text);
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, p.tertiary);
    ImGui::SetNextItemWidth(px(width));
    draw();
    ImGui::PopStyleColor(5);
    ImGui::PopStyleVar(3);
    ui::pop_font();
}

const char* lan_error_text(lan_lobby::Error error) {
    const Texts& t = texts();
    switch (error) {
    case lan_lobby::Error::InvalidAddress: return t.mp_err_address;
    case lan_lobby::Error::CannotOpen: return t.mp_err_open;
    case lan_lobby::Error::NoRandom: return t.mp_err_random;
    case lan_lobby::Error::PlayerLeft: return t.mp_err_left;
    case lan_lobby::Error::ConnectionClosed: return t.mp_err_closed;
    case lan_lobby::Error::HostExpired: return t.mp_err_host_expired;
    case lan_lobby::Error::InvalidInvite: return t.mp_err_invalid;
    case lan_lobby::Error::Unreachable: return t.mp_err_unreachable;
    case lan_lobby::Error::CannotJoin: return t.mp_err_join;
    case lan_lobby::Error::VersionMismatch: return t.mp_err_version;
    case lan_lobby::Error::Full: return t.mp_err_full;
    case lan_lobby::Error::DuplicatePort: return t.mp_err_port;
    case lan_lobby::Error::GuestExpired: return t.mp_err_guest_expired;
    case lan_lobby::Error::RoomGone: return t.mp_err_gone;
    case lan_lobby::Error::None: break;
    }
    return "";
}

}

void App::lan_load_preferences() {
    lan_internet_ = pref("lan_internet") == "1";
    int port = std::atoi(pref("lan_port").c_str());
    lan_port_ = port > 0 && port <= 65535 ? port : lan_lobby::kDefaultPort;
    int delay = std::atoi(pref("lan_input_delay").c_str());
    lan_input_delay_ = delay >= static_cast<int>(lan_lobby::kMinInputDelay) && delay <= static_cast<int>(lan_lobby::kMaxInputDelay)
                           ? delay
                           : static_cast<int>(lan_lobby::kDefaultInputDelay);
}

bool App::lan_active() const {
    lan_lobby::Status status = lan_lobby_.snapshot().status;
    return status != lan_lobby::Status::Idle && status != lan_lobby::Status::Error;
}

void App::lan_update() {
    lan_lobby::Snapshot room = lan_lobby_.snapshot();
    if (room.status != lan_lobby::Status::Ready) {
        return;
    }
    const auto& launch = room.launch;
    const std::string filename = "lan-player-" + std::to_string(launch.slot + 1) + ".log";
    bool started = start_match(filename, {
        {"WP_DETERMINISTIC", "1"}, {"WP_NET_ADDRS", launch.addresses}, {"WP_NET_SLOT", std::to_string(launch.slot)},
        {"WP_NET_SECRET", launch.secret}, {"WP_NET_BIND_LOCAL", "1"},
        {"WP_NET_LANGUAGE", std::string(lan_lobby::kMatchLanguages[launch.match.language])},
        {"WP_NET_PAL60", launch.match.pal60 ? "1" : "0"}, {"WP_INPUT_DELAY", std::to_string(launch.match.input_delay)},
        {"WP_LOG_FILE", "logs/" + filename}
    });
    lan_lobby_.cancel();
    if (!started) {
        lan_error_ = texts().mp_launch_failed;
    }
}

bool App::start_match(const std::string& log_name, const std::vector<std::pair<std::string, std::string>>& environment) {
    std::error_code error;
    const auto logs = std::filesystem::absolute(project_.root / "logs", error);
    if (!error) {
        std::filesystem::create_directories(logs, error);
    }
    if (error || !start_detached(utf8_of(project_.executable()), project_.root, environment, &match_process_)) {
        return false;
    }
    if (match_process_) {
        match_log_ = logs / log_name;
        // The game shows its own activity.
        wp::discord::stop();
        presence_on_ = false;
    } else {
        quit_ = true;
    }
    return true;
}

bool App::match_running() const {
    return match_process_ != nullptr;
}

bool App::match_ended() {
    int code = 0;
    if (!process_ended(match_process_, code)) {
        return false;
    }
    show_session_notice(code);
    return true;
}

void App::show_session_notice(int code) {
    session_code_ = code;
    session_detail_.clear();
    if (code != kExitClosed && code != kExitPlayerLeft && code != kExitConnectionLost && !match_log_.empty()) {
        session_detail_ = last_network_message(match_log_);
    }
    set_page(Page::Multiplayer);
}

void App::session_modal() {
    if (!begin_dialog("session-ended", session_code_.has_value())) {
        return;
    }
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    const float inner = px(440) - px(48);
    const int code = session_code_.value_or(kExitClosed);
    ui::text(t.mp_ended_title, Font::Semibold, 17.0f, p.text);
    ui::gap(8);
    ui::text(code == kExitClosed           ? t.mp_ended_closed
             : code == kExitPlayerLeft     ? t.mp_ended_left
             : code == kExitConnectionLost ? t.mp_ended_lost
                                           : t.mp_ended_error,
             Font::Regular, ui::size::kBody, p.secondary, inner);
    if (!session_detail_.empty()) {
        ui::gap(8);
        ui::text(session_detail_.c_str(), Font::Regular, ui::size::kDetail, p.tertiary, inner);
    }
    ui::gap(22);
    const ImVec2 at = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(ImVec2(at.x + inner - px(110), at.y));
    if (ui::button(t.mp_ended_accept, Kind::Primary, 110.0f) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_Enter, false)) {
        session_code_.reset();
        ImGui::CloseCurrentPopup();
    }
    end_dialog();
}

namespace {

struct Received {
    std::string code;
    vpn::Network network;
};

// The message that the host sends: the code of the room and, if they play over the internet, the data of their network.
Received read_invitation(const std::string& text) {
    Received received;
    const size_t start = text.find("WPI1-");
    if (start != std::string::npos) {
        received.code = text.substr(start, text.find_first_of(" \t\r\n", start) - start);
    }
    const std::string label = "Radmin VPN: ";
    const size_t network = text.find(label);
    if (network != std::string::npos) {
        const std::string line = text.substr(network + label.size(), text.find_first_of("\r\n", network) - network - label.size());
        const size_t middle = line.find(" / ");
        if (middle != std::string::npos) {
            received.network = {line.substr(0, middle), line.substr(middle + 3)};
            received.network.password.erase(received.network.password.find_last_not_of(" \t") + 1);
        }
    }
    return received;
}

bool link_button(const char* label, bool open) {
    const ui::Palette& p = ui::palette();
    const ImVec2 at = ImGui::GetCursorScreenPos();
    const ImVec2 size = ui::text_size(label, Font::Semibold, ui::size::kDetail);
    const bool pressed = ImGui::InvisibleButton(label, ImVec2(size.x + px(26), size.y + px(10)));
    const ImU32 color = ImGui::IsItemHovered() || ImGui::IsItemFocused() ? p.text : p.secondary;
    const ImVec2 after = ImGui::GetCursorScreenPos();
    ImGui::SetCursorScreenPos(at + ImVec2(0, px(5)));
    ui::text(label, Font::Semibold, ui::size::kDetail, color);
    ui::chevron(at + ImVec2(size.x + px(14), px(5) + size.y * 0.5f), px(9), color, !open);
    ImGui::SetCursorScreenPos(after);
    return pressed;
}

}

bool App::needs_refresh() const {
    return page_ == Page::Multiplayer;
}

void App::vpn_update() {
    const uint64_t now = SDL_GetTicks();
    if (vpn_checked_ != 0 && now - vpn_checked_ < 700) {
        return;
    }
    vpn_checked_ = now;
    lan_addresses_ = lan_lobby::local_addresses();
    const vpn::State state = vpn::state();
    // The step that was missing is done: go on with what the player wanted.
    if (vpn_seen_ && *vpn_seen_ == vpn::State::NoNetwork && state == vpn::State::Ready) {
        vpn_guide_ = false;
        set_pref("vpn_shared", "1");
    }
    vpn_seen_ = state;
}

std::string App::room_address() const {
    const std::string chosen = pref("lan_manual_address");
    if (std::find(lan_addresses_.begin(), lan_addresses_.end(), chosen) != lan_addresses_.end()) {
        return chosen;
    }
    if (lan_internet_) {
        auto radmin = std::find_if(lan_addresses_.begin(), lan_addresses_.end(), vpn::is_radmin);
        auto any = radmin != lan_addresses_.end() ? radmin : std::find_if(lan_addresses_.begin(), lan_addresses_.end(), vpn::is_vpn);
        return any == lan_addresses_.end() ? std::string() : *any;
    }
    const std::string usual = lan_lobby::default_address();
    if (!usual.empty() && !vpn::is_vpn(usual)) {
        return usual;
    }
    auto other = std::find_if(lan_addresses_.begin(), lan_addresses_.end(), [](const std::string& ip) { return !vpn::is_vpn(ip) && ip.rfind("127.", 0) != 0 && ip.rfind("169.254.", 0) != 0; });
    return other == lan_addresses_.end() ? std::string() : *other;
}

vpn::Network App::own_network() {
    vpn::Network network{pref("vpn_name"), pref("vpn_password")};
    if (network.name.empty() || network.password.empty()) {
        network = vpn::new_network();
        set_pref("vpn_name", network.name);
        set_pref("vpn_password", network.password);
    }
    return network;
}

std::string App::invitation_text(const std::string& code) {
    std::string text = std::string(party::pick("Join my Wii Party Compiled room. Copy this whole message and press \"Paste invitation\" in Online.",
                                               "Únete a mi sala de Wii Party Compiled. Copia este mensaje entero y pulsa «Pegar invitación» en Online.",
                                               "Únete á miña sala de Wii Party Compiled. Copia esta mensaxe enteira e preme «Pegar invitación» en Online.",
                                               "Wii Party Compiled odama katıl. Bu mesajın tamamını kopyala ve Online'da \"Daveti yapıştır\"a bas.")) + "\n" + code;
    if (lan_internet_ && pref("vpn_shared") == "1") {
        const vpn::Network network = own_network();
        text += "\nRadmin VPN: " + network.name + " / " + network.password;
    }
    return text;
}

void App::accept_invitation(const std::string& text) {
    lan_error_.clear();
    const Received received = read_invitation(text);
    if (received.code.empty()) {
        lan_error_ = party::pick("There is no invitation in the clipboard. Copy the message you were sent and press the button again.",
                                 "No hay ninguna invitación copiada. Copia el mensaje que te han enviado y vuelve a pulsar el botón.",
                                 "Non hai ningunha invitación copiada. Copia a mensaxe que che enviaron e volve premer o botón.",
                                 "Panoda davet yok. Sana gönderilen mesajı kopyala ve düğmeye yeniden bas.");
        return;
    }
    const std::string address = lan_lobby::invite_address(received.code);
    if (address.empty()) {
        lan_error_ = texts().mp_err_invalid;
        return;
    }
    if (vpn::is_radmin(address)) {
        lan_internet_ = true;
        set_pref("lan_internet", "1");
        const bool new_network = !received.network.name.empty() && !received.network.password.empty() &&
                                 (received.network.name != pref("vpn_name") || pref("vpn_shared") != "1");
        if (new_network) {
            set_pref("vpn_name", received.network.name);
            set_pref("vpn_password", received.network.password);
            set_pref("vpn_shared", "0");
        }
        vpn_guest_ = true;
        vpn_guide_ = new_network;
        lan_pending_ = received.code;
        return;
    }
    lan_lobby_.join(received.code, static_cast<uint16_t>(lan_port_), kLanBuild);
}

// What is missing to play over the internet, one step at a time.
void App::vpn_steps(float width) {
    const ui::Palette& p = ui::palette();
    const vpn::State state = vpn_seen_.value_or(vpn::State::Ready);
    const vpn::Progress progress = vpn_installer_.progress();
    ui::text(party::pick("Get ready to play over the internet (only once)", "Prepara el juego por internet (solo una vez)", "Prepara o xogo por internet (só unha vez)",
                         "İnternetten oynamaya hazırlan (yalnızca bir kez)"),
             Font::Semibold, ui::size::kDetail, p.secondary);
    ui::gap(10);
    Card card(width);
    const char* open_label = party::pick("Open Radmin VPN", "Abrir Radmin VPN", "Abrir Radmin VPN", "Radmin VPN'i aç");
    if (state == vpn::State::Missing) {
        const char* detail = progress == vpn::Progress::Downloading
                                 ? party::pick("Downloading (53 MB)...", "Descargando (53 MB)...", "Descargando (53 MB)...", "İndiriliyor (53 MB)...")
                             : progress == vpn::Progress::Installing
                                 ? party::pick("Installing. Windows will ask for your permission.", "Instalando. Windows te pedirá permiso.", "Instalando. Windows pedirache permiso.", "Kuruluyor. Windows izin isteyecek.")
                                 : party::pick("A free program, made by Famatech, that joins your PC with those of your friends. By installing it you accept its terms.",
                                               "Un programa gratuito, de Famatech, que une tu PC con los de tus amigos. Al instalarlo aceptas sus condiciones.",
                                               "Un programa gratuíto, de Famatech, que une o teu PC cos das túas amizades. Ao instalalo aceptas as súas condicións.",
                                               "PC'ni arkadaşlarınınkiyle birleştiren, Famatech yapımı ücretsiz bir program. Kurarak koşullarını kabul edersin.");
        row(width, party::pick("Install Radmin VPN", "Instalar Radmin VPN", "Instalar Radmin VPN", "Radmin VPN'i kur"), detail, 260.0f, 36.0f, [&] {
            const bool ready = !vpn_installer_.running();
            if (ui::button(party::pick("Terms", "Condiciones", "Condicións", "Koşullar"), Kind::Ghost, 120.0f, ready)) {
                SDL_OpenURL("https://www.radmin-vpn.com/eula/");
            }
            ImGui::SameLine(0, px(10));
            if (ui::button(party::pick("Install", "Instalar", "Instalar", "Kur"), Kind::Primary, 130.0f, ready)) {
                vpn_installer_.start([] { wake_main_loop(); });
            }
        });
        if (progress == vpn::Progress::Failed || progress == vpn::Progress::Cancelled) {
            inset_separator(width);
            row(width,
                progress == vpn::Progress::Cancelled
                    ? party::pick("You did not give permission to install it.", "No diste permiso para instalarlo.", "Non deches permiso para instalalo.", "Kurulum için izin vermedin.")
                    : party::pick("It could not be installed.", "No se pudo instalar.", "Non se puido instalar.", "Kurulamadı."),
                party::pick("Try again, or install it yourself from its website.", "Inténtalo otra vez o instálalo desde su web.", "Téntao outra vez ou instálao desde a súa web.",
                            "Yeniden dene veya web sitesinden kendin kur."),
                130.0f, 36.0f, [&] {
                    if (ui::button(party::pick("Website", "Ir a la web", "Ir á web", "Web sitesi"), Kind::Secondary, 130.0f)) {
                        SDL_OpenURL("https://www.radmin-vpn.com/");
                    }
                });
        }
    } else if (state == vpn::State::Off) {
        row(width, party::pick("Turn on Radmin VPN", "Enciende Radmin VPN", "Acende Radmin VPN", "Radmin VPN'i aç"),
            party::pick("Open it and press its power button.", "Ábrelo y pulsa su botón de encendido.", "Ábreo e preme o seu botón de acendido.", "Aç ve güç düğmesine bas."), 180.0f, 36.0f, [&] {
                if (ui::button(open_label, Kind::Primary, 180.0f)) {
                    vpn::open();
                }
            });
    } else {
        const vpn::Network network = own_network();
        row(width,
            vpn_guest_ ? party::pick("Join your friend's network", "Únete a la red de tu amigo", "Únete á rede da túa amizade", "Arkadaşının ağına katıl")
                       : party::pick("Create your private network", "Crea tu red privada", "Crea a túa rede privada", "Özel ağını oluştur"),
            vpn_guest_ ? party::pick("In Radmin VPN choose \"Join network\" and paste this name and password.", "En Radmin VPN elige «Unirse a una red» y pega este nombre y contraseña.",
                                     "En Radmin VPN elixe «Unirse a unha rede» e pega este nome e contrasinal.", "Radmin VPN'de \"Ağa katıl\"ı seç; bu adı ve parolayı yapıştır.")
                       : party::pick("In Radmin VPN choose \"Create network\" and paste this name and password. Your invitations will include them.",
                                     "En Radmin VPN elige «Crear red» y pega este nombre y contraseña. Tus invitaciones los incluirán.",
                                     "En Radmin VPN elixe «Crear rede» e pega este nome e contrasinal. As túas invitacións incluiranos.",
                                     "Radmin VPN'de \"Ağ oluştur\"u seç; bu adı ve parolayı yapıştır. Davetlerin bunları içerecek."),
            180.0f, 36.0f, [&] {
                if (ui::button(open_label, Kind::Primary, 180.0f)) {
                    vpn::open();
                }
            });
        const char* names[] = {party::pick("Name", "Nombre", "Nome", "Ad"), party::pick("Password", "Contraseña", "Contrasinal", "Parola")};
        const std::string values[] = {network.name, network.password};
        for (int i = 0; i < 2; i++) {
            inset_separator(width);
            ImGui::PushID(i);
            row(width, names[i], values[i].c_str(), 130.0f, 36.0f, [&] {
                if (ui::button(vpn_copied_ == i ? texts().mp_copied : party::pick("Copy", "Copiar", "Copiar", "Kopyala"), Kind::Secondary, 130.0f)) {
                    SDL_SetClipboardText(values[i].c_str());
                    vpn_copied_ = i;
                }
            });
            ImGui::PopID();
        }
        if (state == vpn::State::Ready) {
            inset_separator(width);
            row(width, party::pick("Already in that network?", "¿Ya estás en esa red?", "Xa estás nesa rede?", "O ağda mısın?"), nullptr, 130.0f, 36.0f, [&] {
                if (ui::button(party::pick("Continue", "Continuar", "Continuar", "Devam"), Kind::Primary, 130.0f)) {
                    vpn_guide_ = false;
                    set_pref("vpn_shared", "1");
                }
            });
        }
    }
    card.end();
    if (!lan_pending_.empty()) {
        ui::gap(8);
        ui::text(party::pick("Your invitation is kept: you will join the room when this is done.", "Tu invitación queda guardada: entrarás en la sala cuando acabes estos pasos.",
                             "A túa invitación queda gardada: entrarás na sala cando remates estes pasos.", "Davetin saklandı: bu adımlar bitince odaya katılacaksın."),
                 Font::Regular, ui::size::kDetail, p.tertiary, width);
    }
}

void App::multiplayer_page(float width) {
    using Status = lan_lobby::Status;
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    if (!lan_scanned_) {
        lan_load_preferences();
        lan_scanned_ = true;
    }
    vpn_update();
    heading(party::pick("Play online", "Jugar online", "Xogar en liña", "Çevrimiçi oyna"),
            party::pick("Up to four players, each on their own PC and with the same version.", "Hasta cuatro jugadores, cada uno en su PC y con la misma versión.",
                        "Ata catro xogadores, cada un no seu PC e coa mesma versión.", "Herkes kendi PC'sinde ve aynı sürümle, dört oyuncuya kadar."),
            width);
    lan_lobby::Snapshot room = lan_lobby_.snapshot();
    const bool idle = room.status == Status::Idle || room.status == Status::Error;
    const bool valid_port = lan_port_ > 0 && lan_port_ <= 65535;

    if (idle) {
#ifdef _WIN32
        int place = lan_internet_ ? 1 : 0;
        if (ui::segmented("lan-place", {party::pick("At home", "En casa", "Na casa", "Evde"), party::pick("Over the internet", "Por internet", "Por internet", "İnternetten")}, place)) {
            lan_internet_ = place == 1;
            set_pref("lan_internet", lan_internet_ ? "1" : "0");
            lan_error_.clear();
            lan_pending_.clear();
            vpn_guide_ = vpn_guest_ = false;
        }
        ui::gap(18);
#endif
        const bool steps = lan_internet_ && (vpn_guide_ || vpn_seen_.value_or(vpn::State::Ready) != vpn::State::Ready);
        if (steps) {
            vpn_steps(width);
            ui::gap(20);
        } else if (!lan_pending_.empty()) {
            lan_lobby_.join(std::exchange(lan_pending_, {}), static_cast<uint16_t>(lan_port_), kLanBuild);
        }
        const std::string address = room_address();
        Card card(width);
        row(width, t.mp_host,
            lan_internet_ ? party::pick("The invitation is copied by itself. Send it to your friends.", "La invitación se copia sola. Envíasela a tus amigos.",
                                        "A invitación cópiase soa. Envíalla ás túas amizades.", "Davet kendiliğinden kopyalanır. Arkadaşlarına gönder.")
                          : party::pick("For PCs on the same router. The invitation is copied by itself.", "Para los PC del mismo router. La invitación se copia sola.",
                                        "Para os PC do mesmo router. A invitación cópiase soa.", "Aynı yönlendiricideki PC'ler için. Davet kendiliğinden kopyalanır."),
            190.0f, 36.0f, [&] {
                if (ui::button(t.mp_create, Kind::Primary, 190.0f, valid_port && !address.empty() && !steps)) {
                    lan_error_.clear();
                    lan_copied_ = false;
                    lan_auto_copy_ = true;
                    lan_lobby_.host(address, static_cast<uint16_t>(lan_port_), kLanBuild,
                                    {static_cast<uint32_t>(lan_input_delay_), static_cast<uint8_t>(match_language()), match_pal60()});
                }
            });
        inset_separator(width);
        row(width, t.mp_join_label,
            party::pick("Copy the message your friend sent you and press the button.", "Copia el mensaje que te ha enviado tu amigo y pulsa el botón.",
                        "Copia a mensaxe que che enviou a túa amizade e preme o botón.", "Arkadaşının gönderdiği mesajı kopyala ve düğmeye bas."),
            190.0f, 36.0f, [&] {
                if (ui::button(party::pick("Paste invitation", "Pegar invitación", "Pegar invitación", "Daveti yapıştır"), Kind::Secondary, 190.0f, valid_port)) {
                    char* clipboard = SDL_GetClipboardText();
                    accept_invitation(clipboard ? clipboard : "");
                    SDL_free(clipboard);
                }
            });
        card.end();
        if (address.empty() && !steps) {
            ui::gap(10);
            ui::text(t.mp_no_network, Font::Regular, ui::size::kDetail, p.danger, width);
        }
    } else {
        Card card(width);
        if (room.status == Status::Connecting) {
            row(width, t.mp_connecting, nullptr, 110.0f, 36.0f, [&] {
                if (ui::button(t.mp_cancel, Kind::Secondary, 110.0f)) {
                    lan_lobby_.cancel();
                }
            });
        } else if (room.status == Status::Waiting || room.status == Status::Starting) {
            const bool hosting = !room.invite.empty();
            if (hosting && std::exchange(lan_auto_copy_, false)) {
                lan_copied_ = SDL_SetClipboardText(invitation_text(room.invite).c_str());
            }
            for (size_t i = 0; i < room.players.size(); ++i) {
                std::string label = format(t.mp_player, std::to_string(i + 1)) + (i == 0 ? std::string("  ") + t.mp_host_tag : std::string());
                row(width, label.c_str(), nullptr, 0.0f, 18.0f, [] {});
                inset_separator(width);
            }
            if (room.status == Status::Starting) {
                row(width, t.mp_starting, nullptr, 0.0f, 36.0f, [] {});
            } else if (hosting) {
                const bool alone = room.players.size() < 2;
                row(width,
                    alone ? party::pick("Waiting for your friends...", "Esperando a tus amigos...", "Agardando polas túas amizades...", "Arkadaşların bekleniyor...")
                          : party::pick("Ready to start", "Todo listo para empezar", "Todo listo para comezar", "Başlamaya hazır"),
                    lan_copied_ ? party::pick("The invitation is copied: paste it in a chat with them.", "La invitación está copiada: pégala en un chat con ellos.",
                                              "A invitación está copiada: pégaa nun chat con elas.", "Davet kopyalandı: sohbete yapıştır.")
                                : party::pick("Copy the invitation and send it to them.", "Copia la invitación y envíasela.", "Copia a invitación e envíalla.", "Daveti kopyala ve gönder."),
                    340.0f, 36.0f, [&] {
                        if (ui::button(t.mp_copy, Kind::Secondary, 160.0f)) {
                            lan_copied_ = SDL_SetClipboardText(invitation_text(room.invite).c_str());
                        }
                        ImGui::SameLine(0, px(10));
                        if (ui::button(t.mp_start, Kind::Primary, 170.0f, !alone)) {
                            lan_lobby_.start_match();
                        }
                    });
                inset_separator(width);
                row(width, t.mp_close_label, t.mp_close_detail, 150.0f, 36.0f, [&] {
                    if (ui::button(t.mp_close, Kind::Secondary, 150.0f)) {
                        lan_lobby_.cancel();
                    }
                });
            } else {
                row(width, t.mp_waiting, nullptr, 150.0f, 36.0f, [&] {
                    if (ui::button(t.mp_leave, Kind::Secondary, 150.0f)) {
                        lan_lobby_.cancel();
                    }
                });
            }
        }
        card.end();
    }
    const std::string error = room.error != lan_lobby::Error::None && lan_error_.empty() ? lan_error_text(room.error) : lan_error_;
    if (idle && !error.empty()) {
        ui::gap(10);
        ui::text(error.c_str(), Font::Regular, ui::size::kDetail, p.danger, width);
    }
    if (idle) {
        ui::gap(18);
        if (link_button(party::pick("More options", "Más opciones", "Máis opcións", "Diğer seçenekler"), lan_options_)) {
            lan_options_ = !lan_options_;
        }
        if (lan_options_) {
            ui::gap(8);
            room_options(width);
        }
    }
}

int App::match_language() const {
    const auto& languages = lan_lobby::kMatchLanguages;
    auto usual = std::find(languages.begin(), languages.end(), default_match_language(value("system.interface_language")));
    return lan_match_language_.value_or(static_cast<int>(usual - languages.begin()));
}

bool App::match_pal60() const {
    return lan_match_pal60_.value_or(wp::settings::flag("system.pal60", nullptr));
}

void App::room_options(float width) {
    const ui::Palette& p = ui::palette();
    const Texts& t = texts();
    Card card(width);
    int language = match_language();
    std::vector<std::string> labels;
    for (std::string_view code : lan_lobby::kMatchLanguages) {
        labels.push_back(wp::options::shown_value("system.language", std::string(code)));
    }
    row(width, t.mp_language, t.mp_language_detail, 200.0f, 36.0f, [&] {
        if (ui::dropdown("match-language", labels, language, 200.0f)) {
            lan_match_language_ = language;
        }
    });
    inset_separator(width);
    row(width, t.mp_pal60, t.mp_pal60_detail, 42.0f, 24.0f, [&] {
        const bool pal60 = match_pal60();
        if (ui::toggle("match-pal60", pal60)) {
            lan_match_pal60_ = !pal60;
        }
    });
#ifdef _WIN32
    if (lan_internet_ && vpn_seen_.value_or(vpn::State::Missing) != vpn::State::Missing) {
        inset_separator(width);
        row(width, "Radmin VPN",
            party::pick("Open it, or prepare a network to invite someone new.", "Ábrelo o prepara una red para invitar a alguien nuevo.", "Ábreo ou prepara unha rede para invitar a alguén novo.",
                        "Aç veya yeni birini davet etmek için bir ağ hazırla."),
            270.0f, 36.0f, [&] {
                if (ui::button(party::pick("New network", "Nueva red", "Nova rede", "Yeni ağ"), Kind::Secondary, 130.0f)) {
                    const vpn::Network network = vpn::new_network();
                    set_pref("vpn_name", network.name);
                    set_pref("vpn_password", network.password);
                    set_pref("vpn_shared", "0");
                    vpn_guide_ = true;
                    vpn_guest_ = false;
                    vpn_copied_ = -1;
                }
                ImGui::SameLine(0, px(10));
                if (ui::button(party::pick("Open", "Abrir", "Abrir", "Aç"), Kind::Secondary, 130.0f)) {
                    vpn::open();
                }
            });
    }
#endif
    inset_separator(width);
    std::vector<std::string> addresses = {party::pick("Automatic", "Automática", "Automática", "Otomatik")};
    int index = 0;
    const std::string chosen = pref("lan_manual_address");
    for (const std::string& ip : lan_addresses_) {
        addresses.push_back(adapter_label(ip));
        if (ip == chosen) {
            index = static_cast<int>(addresses.size()) - 1;
        }
    }
    row(width, t.mp_address, t.mp_address_detail, 240.0f, 36.0f, [&] {
        if (ui::dropdown("address", addresses, index, 240.0f)) {
            set_pref("lan_manual_address", index > 0 && static_cast<size_t>(index) <= lan_addresses_.size() ? lan_addresses_[static_cast<size_t>(index) - 1] : std::string());
        }
    });
    inset_separator(width);
    row(width, t.mp_port, t.mp_port_detail, 120.0f, 36.0f, [&] {
        field(120.0f, [&] {
            if (ImGui::InputInt("##port", &lan_port_, 0, 0) && lan_port_ > 0 && lan_port_ <= 65535) {
                set_pref("lan_port", std::to_string(lan_port_));
            }
        });
    });
    inset_separator(width);
    std::vector<std::string> delays;
    for (uint32_t delay = lan_lobby::kMinInputDelay; delay <= lan_lobby::kMaxInputDelay; ++delay) {
        delays.push_back(format(t.mp_frames, std::to_string(delay)));
    }
    row(width, t.mp_delay, t.mp_delay_detail, 200.0f, 36.0f, [&] {
        int delay = lan_input_delay_ - static_cast<int>(lan_lobby::kMinInputDelay);
        if (ui::dropdown("delay", delays, delay, 200.0f)) {
            lan_input_delay_ = delay + static_cast<int>(lan_lobby::kMinInputDelay);
            set_pref("lan_input_delay", std::to_string(lan_input_delay_));
        }
    });
    card.end();
    ui::gap(8);
    ui::text(t.mp_footer, Font::Regular, ui::size::kDetail, p.tertiary, width);
}