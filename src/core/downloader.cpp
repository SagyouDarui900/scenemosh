// downloader.cpp — see downloader.hpp.

#include "downloader.hpp"

#include "process.hpp"
#include "sha256.hpp"

#include <array>
#include <fstream>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wininet.h>
#ifdef _MSC_VER
#pragma comment(lib, "wininet.lib")
#endif
#endif

namespace hybrid {

const FFglitchRelease& expected_ffglitch_release() {
    static const FFglitchRelease release;
    return release;
}

bool verify_release_archive(const std::filesystem::path& zip_path,
                            const FFglitchRelease& release) {
    std::error_code ec;
    const auto size = std::filesystem::file_size(zip_path, ec);
    if (ec || size != release.size_bytes) return false;
    return sha256_file_hex(zip_path) == release.sha256;
}

bool download_file(const std::string& url,
                   const std::filesystem::path& dest_path,
                   ILogger* logger) {
#ifdef _WIN32
    HINTERNET session = InternetOpenW(L"scenemosh", INTERNET_OPEN_TYPE_PRECONFIG,
                                      nullptr, nullptr, 0);
    if (session == nullptr) {
        log_error(logger, "download: InternetOpen failed");
        return false;
    }
    // Bound the download instead of waiting forever (L6): 60 s to
    // connect, 600 s for a stalled transfer (the POSIX curl path
    // already has a 600 s timeout).
    const DWORD connect_timeout_ms = 60000;
    const DWORD transfer_timeout_ms = 600000;
    InternetSetOptionW(session, INTERNET_OPTION_CONNECT_TIMEOUT,
                       const_cast<DWORD*>(&connect_timeout_ms),
                       sizeof(connect_timeout_ms));
    InternetSetOptionW(session, INTERNET_OPTION_RECEIVE_TIMEOUT,
                       const_cast<DWORD*>(&transfer_timeout_ms),
                       sizeof(transfer_timeout_ms));
    InternetSetOptionW(session, INTERNET_OPTION_SEND_TIMEOUT,
                       const_cast<DWORD*>(&transfer_timeout_ms),
                       sizeof(transfer_timeout_ms));
    std::wstring wide_url;
    {
        const int size = MultiByteToWideChar(CP_UTF8, 0, url.data(),
                                             static_cast<int>(url.size()), nullptr, 0);
        wide_url.assign(static_cast<std::size_t>(size > 0 ? size : 0), L'\0');
        if (size > 0) {
            MultiByteToWideChar(CP_UTF8, 0, url.data(), static_cast<int>(url.size()),
                                wide_url.data(), size);
        }
    }
    HINTERNET request = InternetOpenUrlW(session, wide_url.c_str(),
                                         nullptr, 0,
                                         INTERNET_FLAG_RELOAD | INTERNET_FLAG_NO_CACHE_WRITE, 0);
    if (request == nullptr) {
        log_error(logger, "download: InternetOpenUrl failed for " + url);
        InternetCloseHandle(session);
        return false;
    }
    DWORD status_code = 0;
    DWORD status_size = sizeof(status_code);
    if (HttpQueryInfoW(request, HTTP_QUERY_STATUS_CODE | HTTP_QUERY_FLAG_NUMBER,
                       &status_code, &status_size, nullptr) &&
        (status_code < 200 || status_code >= 300)) {
        log_error(logger, "download: HTTP status " + std::to_string(status_code) +
                              " for " + url);
        InternetCloseHandle(request);
        InternetCloseHandle(session);
        return false;
    }
    std::ofstream out(dest_path, std::ios::binary | std::ios::trunc);
    if (!out) {
        log_error(logger, "download: cannot open " + path_to_utf8(dest_path));
        InternetCloseHandle(request);
        InternetCloseHandle(session);
        return false;
    }
    std::array<char, 65536> buf{};
    DWORD read = 0;
    bool ok = true;
    for (;;) {
        if (!InternetReadFile(request, buf.data(), static_cast<DWORD>(buf.size()), &read)) {
            ok = false;
            break;
        }
        if (read == 0) break;
        out.write(buf.data(), read);
        if (!out) { ok = false; break; }
    }
    InternetCloseHandle(request);
    InternetCloseHandle(session);
    if (!ok) log_error(logger, "download: read/write failed for " + path_to_utf8(dest_path));
    return ok;
#else
    const ProcessResult result = run_capture(
        "/usr/bin/curl",
        {"-sL", "--fail", "-o", path_to_utf8(dest_path), url},
        std::nullopt, 600000);
    if (!result.started || result.exit_code != 0) {
        log_error(logger, "download: curl failed for " + url + ": " + result.stderr_text);
        return false;
    }
    return true;
#endif
}

namespace {

// Escape a path for a PowerShell single-quoted string: ' becomes ''
// (L6: a ' in the user name under AppData used to break the command
// or allow injection).
std::string ps_quote(const std::filesystem::path& p) {
    std::string s = path_to_utf8(p);
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "''";
        else out += c;
    }
    out += "'";
    return out;
}

// Full path to powershell.exe (L6): a bare name depends on the
// CreateProcess search order.
std::filesystem::path powershell_exe() {
#ifdef _WIN32
    wchar_t sysroot[MAX_PATH];
    const DWORD len =
        ::GetEnvironmentVariableW(L"SystemRoot", sysroot, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        return std::filesystem::path(sysroot) / L"System32" /
               L"WindowsPowerShell" / L"v1.0" / L"powershell.exe";
    }
#endif
    return std::filesystem::path("powershell.exe");
}

bool extract_with_unzip(const std::filesystem::path& zip_path,
                        const std::filesystem::path& dest_dir,
                        ILogger* logger) {
#ifdef _WIN32
    // PowerShell Expand-Archive, run through powershell.exe.
    const std::string script = "Expand-Archive -LiteralPath " +
        ps_quote(zip_path) + " -DestinationPath " + ps_quote(dest_dir) +
        " -Force";
    const ProcessResult result = run_capture(
        powershell_exe(),
        {"-NoProfile", "-Command", script}, std::nullopt, 600000);
    if (!result.started || result.exit_code != 0) {
        log_error(logger, "extract: Expand-Archive failed: " + result.stderr_text);
        return false;
    }
    return true;
#else
    const ProcessResult result = run_capture(
        "/usr/bin/unzip",
        {"-o", "-q", path_to_utf8(zip_path), "-d", path_to_utf8(dest_dir)},
        std::nullopt, 600000);
    if (!result.started || result.exit_code != 0) {
        log_error(logger, "extract: unzip failed: " + result.stderr_text);
        return false;
    }
    return true;
#endif
}

} // namespace

bool extract_ffglitch(const std::filesystem::path& zip_path,
                      const std::filesystem::path& tool_dir,
                      ILogger* logger) {
    std::error_code ec;
    std::filesystem::create_directories(tool_dir, ec);
    const std::filesystem::path staging = tool_dir / "_extract";
    std::filesystem::remove_all(staging, ec);
    if (!extract_with_unzip(zip_path, staging, logger)) {
        std::filesystem::remove_all(staging, ec);
        return false;
    }
#ifdef _WIN32
    const std::string ffgac_name = "ffgac.exe";
    const std::string ffedit_name = "ffedit.exe";
#else
    const std::string ffgac_name = "ffgac";
    const std::string ffedit_name = "ffedit";
#endif
    // Find the tools inside the single top-level folder of the zip.
    std::filesystem::path found_ffgac;
    std::filesystem::path found_ffedit;
    for (const auto& item : std::filesystem::recursive_directory_iterator(staging, ec)) {
        if (ec) break;
        const std::string name = path_to_utf8(item.path().filename());
        if (name == ffgac_name) found_ffgac = item.path();
        if (name == ffedit_name) found_ffedit = item.path();
    }
    bool ok = !found_ffgac.empty() && !found_ffedit.empty();
    if (ok) {
        // Remove an existing tool first (L10): on Windows,
        // rename() fails when the destination already exists, so a
        // half-present install (ffgac.exe there, ffedit.exe missing)
        // used to make ensure_ffglitch() fail once.
        std::error_code rec;
        std::filesystem::remove(tool_dir / ffgac_name, rec);
        rec.clear();
        std::filesystem::rename(found_ffgac, tool_dir / ffgac_name, ec);
        if (ec) ok = false;
        ec.clear();
        std::filesystem::remove(tool_dir / ffedit_name, rec);
        std::filesystem::rename(found_ffedit, tool_dir / ffedit_name, ec);
        if (ec) ok = false;
    }
    if (!ok) log_error(logger, "extract: ffgac/ffedit not found in archive");
    std::filesystem::remove_all(staging, ec);
    return ok;
}

bool ensure_ffglitch(const std::filesystem::path& tool_dir, ILogger* logger) {
    // Presence alone is not enough (L6): a damaged exe that cannot
    // even print its version banner is re-downloaded here instead of
    // failing later, at generation time.
    const std::optional<FFglitchPaths> existing = find_ffglitch(tool_dir);
    if (existing.has_value()) {
        if (detect_tool_version(existing->ffgac).has_value() &&
            detect_tool_version(existing->ffedit).has_value()) {
            return true;
        }
        log_warning(logger,
                    "FFglitch tools look damaged (no version banner); "
                    "re-downloading");
        std::error_code ec;
        std::filesystem::remove(existing->ffgac, ec);
        ec.clear();
        std::filesystem::remove(existing->ffedit, ec);
    }
    const FFglitchRelease& release = expected_ffglitch_release();
    std::error_code ec;
    std::filesystem::create_directories(tool_dir, ec);
    const std::filesystem::path zip_path = tool_dir / "ffglitch.zip";
    log_info(logger, "downloading FFglitch " + release.version + " from " + release.url);
    if (!download_file(release.url, zip_path, logger)) {
        std::filesystem::remove(zip_path, ec);
        return false;
    }
    if (!verify_release_archive(zip_path, release)) {
        log_error(logger, "downloaded archive failed size/SHA-256 verification");
        std::filesystem::remove(zip_path, ec);
        return false;
    }
    if (!extract_ffglitch(zip_path, tool_dir, logger)) {
        std::filesystem::remove(zip_path, ec);
        return false;
    }
    std::filesystem::remove(zip_path, ec);
    return find_ffglitch(tool_dir).has_value();
}

} // namespace hybrid
