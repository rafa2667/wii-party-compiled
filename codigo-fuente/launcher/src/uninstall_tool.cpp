#include "uninstall_tool.h"

#include <fstream>
#include <string>
#include <string_view>

#include "embedded.h"
#include "prefs.h"
#include "subprocess.h"
#include "updater.h"

void place_uninstaller(const std::filesystem::path& root) {
    std::string_view program = blob("uninstaller");
    if (program.empty()) {
        return;
    }
    for (const std::filesystem::path& folder : {launcher_path().parent_path(), root}) {
        std::ofstream file(folder / "Desinstalar Wii Party Compiled.exe", std::ios::binary | std::ios::trunc);
        file.write(program.data(), static_cast<std::streamsize>(program.size()));
        file.close();
        if (file) {
            break;
        }
    }
    // Every folder ever installed to: changing the folder does not delete the previous install. '|' cannot be in a Windows path.
    std::error_code error;
    std::string current = utf8_of(std::filesystem::absolute(root, error));
    std::string roots = pref("roots");
    if (("|" + roots + "|").find("|" + current + "|") == std::string::npos) {
        set_pref("roots", roots.empty() ? current : roots + "|" + current);
    }
    set_pref("launcher", utf8_of(launcher_path()));
}
