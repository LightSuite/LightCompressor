#include <cstdio>
#include <cstring>
#include <cwchar>

#include "../app_version.h"
#include "assoc_hash.h"

// Pure placeholder tests for the app shell: no window, no user state.
static int checks = 0;
static int failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        ++checks;                                                       \
        if (!(cond)) {                                                  \
            ++failures;                                                 \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                               \
    } while (0)

int main()
{
    CHECK(LIGHTCOMPRESSOR_VERSION_MAJOR == 0);
    CHECK(LIGHTCOMPRESSOR_VERSION_MINOR == 1);
    CHECK(LIGHTCOMPRESSOR_VERSION_PATCH == 0);
    CHECK(std::wcscmp(LIGHTCOMPRESSOR_VERSION_WIDE, L"0.1.0") == 0);
    CHECK(std::strcmp(LIGHTCOMPRESSOR_VERSION_ANSI, "0.1.0") == 0);

    // UserChoice hash engines: vectors from the reference managed engine
    // (PS-SFTA), same vectors LightMusic tests against. Pure math, no
    // registry access (set_default/clear_default are never called here).
    using assoc_hash::compute_legacy_hash;
    using assoc_hash::compute_userchoice_latest_hash;
    CHECK(compute_userchoice_latest_hash(L"abc") == std::string("zlBh77ahVSk="));

    const std::wstring sample =
        L".mp3s-1-5-21-3189877592-2274200890-1404665189-1001LightMusic.mp3"
        L"01db520e5e240400d9087240-1a6f-40cc-9ea2-3349035204d6"
        L"{3822B7CA-C2F4-4889-B8CC-4CE39A8FB81C}"
        L"12345678-1234-1234-1234-123456789abc";
    CHECK(compute_userchoice_latest_hash(sample) == std::string("VBnnqRaopGQ="));

    std::wstring upper = sample;
    for (wchar_t& c : upper) {
        if (c >= L'a' && c <= L'z')
            c = static_cast<wchar_t>(c - L'a' + L'A');
    }
    CHECK(compute_userchoice_latest_hash(upper) == std::string("VBnnqRaopGQ="));

    const std::wstring legacy =
        L".mp3s-1-5-21-3189877592-2274200890-1404665189-1001lightmusic.mp3"
        L"01db520e5e24040user choice set via windows user experience "
        L"{d18b6dd5-6124-4341-9318-804003bafa0b}";
    CHECK(compute_legacy_hash(legacy) == std::string("U6Es7iiWOJU="));
    CHECK(compute_legacy_hash(L"").empty());
    CHECK(compute_legacy_hash(L"ab").empty());

    if (failures != 0) {
        std::fprintf(stderr, "TEST_FAILED %d of %d checks\n", failures, checks);
        return 1;
    }
    std::printf("TEST_OK %d checks\n", checks);
    return 0;
}
