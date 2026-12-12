#pragma once
#include <windows.h>
#include <filesystem>
#include <map>
#include <string>
#include <vector>
namespace fm::menu {
enum class Tier { regular, advanced, ini };

// Shared by the menu, the profile reader and the wheel input handlers.
inline constexpr int max_seek_step_seconds = 20;
inline constexpr int max_wheel_volume_step = 10;

struct Field {
    std::string key, label, group, def, kind, choices;
    double low, high;
    bool restart;
    Tier tier = Tier::regular;
    std::string description, note{};
};
const std::vector<Field> &fields();
const Field *field(const std::string &);
std::string key_name(int vk);
int key_code(const std::string &uppercase_token);
bool valid(const Field &, const std::string &);
std::string upper(std::string);
std::map<std::string, std::string> values(const std::string &);
std::string edited(const std::string &, const std::string &, const std::string &);
std::string link_url(const std::string &);
// Empty for unsupported URL shapes. Identities never replace what is stored in youtube.txt.
std::string youtube_identity(const std::string &url);
std::string without_link(const std::string &, const std::string &);
bool read_file(const std::filesystem::path &, std::string &);
bool replace_file(const std::filesystem::path &, const std::string &expected, const std::string &desired,
                  std::string &error);
} // namespace fm::menu
