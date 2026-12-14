// Exercise the actual packaged ASI, not a copy of the plugin's version check.
#include <windows.h>
#include <vise.h>
#include <cstdio>
#include "../src/menu_vise_pause.hpp"

// The release must still load on the Windows x64 VISE 0.4.0 runner. Do not
// silently move the test's host ABI when the development SDK changes.
static_assert(VISE_ABI_MAJOR == 1 && VISE_ABI_MINOR == 1 && sizeof(vise_host_api_v1) == 88,
              "Check the stable VISE runner before changing the release SDK");

int wmain(int argc, wchar_t** argv)
{
    if (argc != 2) return 2;
    const auto module = LoadLibraryW(argv[1]);
    if (!module) {
        std::fprintf(stderr, "Cannot load the radio plugin (Windows error %lu)\n", GetLastError());
        return 1;
    }
    const auto init = reinterpret_cast<vise_plugin_entry_fn>(GetProcAddress(module, "vise_plugin_init"));
    if (!init) {
        std::fprintf(stderr, "Missing vise_plugin_init\n");
        return 1;
    }

    // The entry point validates the host before fill_info. A null info pointer
    // stops there, before any game calls, file creation or background threads.
    vise_host_api_v1 host{};
    host.size = sizeof(host);
    host.abi_major = 1;
    host.abi_minor = 0;
    if (init(&host, nullptr) != VISE_ERR_ABI_MISMATCH) {
        std::fprintf(stderr, "Expected the incompatible ABI 1.0 control to be rejected\n");
        return 1;
    }
    host.abi_minor = 1;
    fm::pause_row::api15::PausePage optional;
    if (optional.supported(&host)) return 1;
    const auto status = init(&host, nullptr);
    if (status != VISE_ERR_INVALID_ARG) {
        std::fprintf(stderr, "VISE 0.4.0 host ABI 1.1: expected info validation, got status %d%s\n",
                     int(status), status == VISE_ERR_ABI_MISMATCH ? " (abi_mismatch)" : "");
        return 1;
    }
    std::puts("PASS: radio plugin accepts VISE 0.4.0 host ABI 1.1 and rejects ABI 1.0");
    return 0;
}
