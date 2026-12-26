// SPDX-License-Identifier: MIT
// Standalone core self-test (roundtrip + corruption). This file is
// opt-in: it produces no code unless LC_SELFTEST_MAIN is defined, so
// the parent build may glob src/core/*.cpp without a duplicate main.
// Build it explicitly (see third_party/BUILD-NOTES.md) as a console
// exe; it only touches a private directory under %TEMP%.
#ifdef LC_SELFTEST_MAIN

#include <cstdio>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "../platform/fileio.h"
#include "lc_api.h"

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                            \
    do {                                                                       \
        ++g_checks;                                                            \
        if (!(cond)) {                                                         \
            ++g_failures;                                                      \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                      \
    } while (0)

using namespace lc::platform;

bool write_file(const std::wstring& path, const std::vector<std::uint8_t>& data) {
    if (!ensure_parent_dir(path)) return false;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const bool ok = write_all(h, data.data(), data.size());
    CloseHandle(h);
    return ok;
}

std::vector<std::uint8_t> read_file(const std::wstring& path) {
    std::vector<std::uint8_t> data(static_cast<std::size_t>(file_size_of(path)));
    if (!data.empty()) read_at(path, 0, data.data(), data.size());
    return data;
}

bool flip_byte(const std::wstring& path, std::uint64_t offset) {
    std::uint8_t b = 0;
    if (!read_at(path, offset, &b, 1)) return false;
    b = static_cast<std::uint8_t>(b ^ 0xFF);
    return write_at(path, offset, &b, 1);
}

void roundtrip(const std::wstring& src_dir, lc::core::ProfileId profile,
               const wchar_t* tag) {
    const std::wstring archive = src_dir + L"-" + tag + L".lcp";
    const std::wstring dest = src_dir + L"-out-" + tag;
    remove_all(archive);
    remove_all(dest);
    std::wstring error;
    lc::JobOptions opts;
    opts.profile = profile;
    opts.archive_path = archive;
    CHECK(lc::compress_paths({src_dir}, opts, nullptr, error));
    if (!error.empty()) std::fprintf(stderr, "compress error: %s\n",
                                     wide_to_utf8(error).c_str());

    lc::JobOptions topts;
    topts.archive_path = archive;
    CHECK(lc::test_archive(topts, nullptr, error));

    std::vector<lc::ArchiveEntryInfo> entries;
    CHECK(lc::list_archive(topts, entries, error));
    bool saw_empty_file = false, saw_empty_dir = false, saw_text = false;
    for (const auto& e : entries) {
        if (e.name.find(L"empty.txt") != std::wstring::npos && e.size == 0 && !e.is_dir)
            saw_empty_file = true;
        if (e.is_dir && e.name.find(L"emptydir") != std::wstring::npos) saw_empty_dir = true;
        if (e.name.find(L"text.txt") != std::wstring::npos) saw_text = true;
    }
    CHECK(saw_empty_file);
    CHECK(saw_empty_dir);
    CHECK(saw_text);

    lc::JobOptions eopts;
    eopts.archive_path = archive;
    eopts.dest_dir = dest;
    CHECK(lc::extract_archive(eopts, nullptr, error));

    const std::wstring base = path_basename(src_dir);
    CHECK(read_file(join_path(join_path(dest, base), L"text.txt")) ==
          read_file(join_path(src_dir, L"text.txt")));
    CHECK(read_file(join_path(join_path(dest, base), L"binary.bin")) ==
          read_file(join_path(src_dir, L"binary.bin")));
    CHECK(read_file(join_path(join_path(dest, base), L"tone.wav")) ==
          read_file(join_path(src_dir, L"tone.wav")));
    CHECK(path_is_dir(join_path(join_path(dest, base), L"emptydir")));
    CHECK(file_size_of(join_path(join_path(dest, base), L"empty.txt")) == 0);

    // Per-entry extraction: one nested entry, then two entries; unknown
    // and empty selections must fail cleanly.
    std::wstring nested_name, text_name;
    for (const auto& e : entries) {
        if (e.name.find(L"nested.txt") != std::wstring::npos) nested_name = e.name;
        if (e.name.find(L"text.txt") != std::wstring::npos) text_name = e.name;
    }
    CHECK(!nested_name.empty());
    CHECK(!text_name.empty());
    const std::wstring one_dest = src_dir + L"-one-" + tag;
    const std::wstring two_dest = src_dir + L"-two-" + tag;
    remove_all(one_dest);
    remove_all(two_dest);
    {
        lc::JobOptions opts1;
        opts1.archive_path = archive;
        opts1.dest_dir = one_dest;
        CHECK(lc::extract_entries(opts1, {nested_name}, nullptr, error));
        CHECK(read_file(join_path(one_dest, slashes_to_back(nested_name))) ==
              read_file(join_path(src_dir, L"sub\\nested.txt")));
        CHECK(!path_exists(join_path(one_dest, slashes_to_back(text_name))));

        lc::JobOptions opts2;
        opts2.archive_path = archive;
        opts2.dest_dir = two_dest;
        CHECK(lc::extract_entries(opts2, {text_name, nested_name}, nullptr, error));
        CHECK(read_file(join_path(two_dest, slashes_to_back(text_name))) ==
              read_file(join_path(src_dir, L"text.txt")));
        CHECK(read_file(join_path(two_dest, slashes_to_back(nested_name))) ==
              read_file(join_path(src_dir, L"sub\\nested.txt")));
        CHECK(!path_exists(join_path(join_path(two_dest, base), L"binary.bin")));

        std::wstring uerr;
        CHECK(!lc::extract_entries(opts1, {L"no-such-entry.txt"}, nullptr, uerr));
        CHECK(!uerr.empty());
        CHECK(!lc::extract_entries(opts1, {}, nullptr, uerr));
        CHECK(!uerr.empty());
    }
    remove_all(one_dest);
    remove_all(two_dest);

    // Corruption: flip a byte inside the first chunk payload.
    const std::wstring corrupt = src_dir + L"-" + tag + L"-corrupt.lcp";
    remove_all(corrupt);
    CopyFileW(archive.c_str(), corrupt.c_str(), FALSE);
    CHECK(flip_byte(corrupt, 48));
    std::wstring cerr;
    lc::JobOptions corrupt_opts = topts;
    corrupt_opts.profile = lc::core::ProfileId::Default;
    corrupt_opts.archive_path = corrupt;
    corrupt_opts.dest_dir = L"";
    CHECK(!lc::test_archive(corrupt_opts, nullptr, cerr));
    // Truncation must fail cleanly too.
    const std::wstring trunc = src_dir + L"-" + tag + L"-trunc.lcp";
    remove_all(trunc);
    CopyFileW(archive.c_str(), trunc.c_str(), FALSE);
    HANDLE h = CreateFileW(trunc.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER off{};
        off.QuadPart = 64;
        SetFilePointerEx(h, off, nullptr, FILE_BEGIN);
        SetEndOfFile(h);
        CloseHandle(h);
    }
    lc::JobOptions xopts;
    xopts.archive_path = trunc;
    cerr.clear();
    CHECK(!lc::test_archive(xopts, nullptr, cerr));
    remove_all(archive);
    remove_all(dest);
    remove_all(corrupt);
    remove_all(trunc);
}

}  // namespace

int wmain() {
    wchar_t tmp[MAX_PATH] = {};
    if (!GetTempPathW(MAX_PATH, tmp)) return 1;
    const std::wstring root = join_path(tmp, L"lc-selftest") +
                              std::to_wstring(GetCurrentProcessId());
    const std::wstring src = join_path(root, L"corpus");
    remove_all(root);
    ensure_dir(join_path(src, L"emptydir"));
    ensure_dir(join_path(src, L"sub"));

    std::vector<std::uint8_t> text;
    for (int i = 0; i < 20000; ++i) {
        const char* line = "The quick brown fox jumps over the lazy dog 0123456789.\n";
        text.insert(text.end(), line, line + std::strlen(line));
    }
    std::mt19937 rng(12345);
    std::vector<std::uint8_t> binary(300000);
    for (auto& b : binary) b = static_cast<std::uint8_t>(rng());
    binary.resize(150000);
    binary.insert(binary.end(), 150000, 0);  // zeros tail
    // 16-bit PCM sine-like tone for the delta filter path.
    std::vector<std::uint8_t> wav;
    const char* hdr = "RIFF....WAVEfmt ";
    wav.insert(wav.end(), hdr, hdr + 16);
    for (int i = 0; i < 40000; ++i) {
        const std::int16_t s = static_cast<std::int16_t>(
            (i * 37) % 20000 - 10000 + (i % 7));
        wav.push_back(static_cast<std::uint8_t>(s & 0xFF));
        wav.push_back(static_cast<std::uint8_t>((s >> 8) & 0xFF));
    }

    CHECK(write_file(join_path(src, L"text.txt"), text));
    CHECK(write_file(join_path(src, L"binary.bin"), binary));
    CHECK(write_file(join_path(src, L"empty.txt"), {}));
    CHECK(write_file(join_path(src, L"tone.wav"), wav));
    CHECK(write_file(join_path(join_path(src, L"sub"), L"nested.txt"),
                     std::vector<std::uint8_t>(4096, 'x')));

    roundtrip(src, lc::core::ProfileId::Default, L"default");
    roundtrip(src, lc::core::ProfileId::Maximum, L"maximum");

    // Per-entry extraction from ZIP (via zip_write dispatch).
    {
        const std::wstring zarchive = join_path(root, L"corpus.zip");
        const std::wstring zdest = join_path(root, L"zip-one-out");
        remove_all(zarchive);
        remove_all(zdest);
        std::wstring error;
        lc::JobOptions zopts;
        zopts.archive_path = zarchive;
        CHECK(lc::compress_paths({src}, zopts, nullptr, error));
        lc::JobOptions lopts;
        lopts.archive_path = zarchive;
        std::vector<lc::ArchiveEntryInfo> zentries;
        CHECK(lc::list_archive(lopts, zentries, error));
        std::wstring znested, ztext;
        for (const auto& e : zentries) {
            if (e.name.find(L"nested.txt") != std::wstring::npos) znested = e.name;
            if (e.name.find(L"text.txt") != std::wstring::npos) ztext = e.name;
        }
        CHECK(!znested.empty());
        CHECK(!ztext.empty());
        zopts.dest_dir = zdest;
        CHECK(lc::extract_entries(zopts, {znested}, nullptr, error));
        CHECK(read_file(join_path(zdest, slashes_to_back(znested))) ==
              read_file(join_path(src, L"sub\\nested.txt")));
        CHECK(!path_exists(join_path(zdest, slashes_to_back(ztext))));
        std::wstring uerr;
        CHECK(!lc::extract_entries(zopts, {L"no-such-entry.txt"}, nullptr, uerr));
        CHECK(!uerr.empty());
        remove_all(zarchive);
        remove_all(zdest);
    }

    // LZMA2-sized chunk: >8 MiB of text exercises the adaptive race.
    const std::wstring big_src = join_path(root, L"bigsrc");
    ensure_dir(big_src);
    std::vector<std::uint8_t> big;
    big.reserve(9ull << 20);
    while (big.size() < (9ull << 20)) big.insert(big.end(), text.begin(), text.end());
    big.resize(9ull << 20);
    CHECK(write_file(join_path(big_src, L"big.txt"), big));
    {
        const std::wstring archive = join_path(root, L"big-max.lcp");
        const std::wstring dest = join_path(root, L"big-out");
        std::wstring error;
        lc::JobOptions opts;
        opts.profile = lc::core::ProfileId::Maximum;
        opts.archive_path = archive;
        CHECK(lc::compress_paths({big_src}, opts, nullptr, error));
        lc::JobOptions eopts;
        eopts.archive_path = archive;
        eopts.dest_dir = dest;
        CHECK(lc::extract_archive(eopts, nullptr, error));
        CHECK(read_file(join_path(join_path(dest, L"bigsrc"), L"big.txt")) == big);
        lc::JobOptions t;
        t.archive_path = archive;
        CHECK(lc::test_archive(t, nullptr, error));
        // Report which codec the big chunk picked (informational).
        std::printf("big archive bytes: %llu (input %llu)\n",
                    static_cast<unsigned long long>(file_size_of(archive)),
                    static_cast<unsigned long long>(big.size()));
    }

    remove_all(root);
    if (g_failures != 0) {
        std::fprintf(stderr, "SELFTEST_FAILED %d of %d checks\n", g_failures, g_checks);
        return 1;
    }
    std::printf("SELFTEST_OK %d checks\n", g_checks);
    return 0;
}

#endif  // LC_SELFTEST_MAIN
