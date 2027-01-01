// context.hpp — process-wide plugin state (handles, generator, tools).
//
// Everything the SDK hands us in RegisterPlugin / Initialize* lives
// here, behind one mutex. The generator worker thread, button callbacks
// (UI thread) and func_proc_video (render thread) all read through it.
//
// Lifetime: init_context() runs in RegisterPlugin; shutdown_context()
// runs in UninitializePlugin and joins the generator worker before any
// handle is dropped.

#pragma once

#include <windows.h>

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <unordered_set>
#include <vector>

#include "sdk.hpp"

#include "ffglitch.hpp"
#include "generator.hpp"

namespace hybrid::plugin {

struct Context {
    HOST_APP_TABLE* host = nullptr;
    EDIT_HANDLE* edit = nullptr;
    LOG_HANDLE* log_handle = nullptr;
    CONFIG_HANDLE* config = nullptr;
    CACHE_HANDLE* cache = nullptr;

    // Guards generator_, tools_, versions_ and rejected_layers_.
    std::mutex mutex;
    std::unique_ptr<Generator> generator;
    std::optional<FFglitchPaths> tools;
    // Version strings from detect_tool_version(); "unknown" when the
    // tools have not been found yet. func_proc_video uses the same
    // strings to rebuild cache file names, so they must match what
    // Generator detected for the job that wrote the cache.
    std::string ffgac_version = "unknown";
    std::string ffedit_version = "unknown";
    // True once refresh_tool_versions_once() has tried to detect the
    // versions (guarded by mutex). It runs at most once per session,
    // so a render thread never spawns a detector process per frame.
    bool version_detection_attempted = false;
    // Layers where a "フレームバッファ" object was found during this
    // session; generation for them is refused without re-scanning.
    std::set<int> rejected_layers;
    // True while a detached thread is downloading / locating FFglitch.
    std::atomic<bool> ensuring_tools{false};
    // Jobs submitted while ensuring_tools is true; the ensure thread
    // submits them once the tools are ready, instead of dropping
    // them (their finished callbacks must still fire exactly once).
    std::vector<Job> queued_jobs;
    // Set by cancel_generator(); a detached ensure thread that finds
    // it set drops its job instead of submitting it. Cleared when a
    // new job is submitted from the UI thread, so a cancel only
    // applies to jobs submitted before it.
    std::atomic<bool> cancel_pending{false};
    // Set by shutdown_context(); a detached ensure thread that finds
    // it set drops its jobs instead of creating a new Generator
    // after shutdown (M4: an unjoined worker using a dead EDIT_HANDLE
    // would crash at DLL unload).
    std::atomic<bool> shutting_down{false};

    // Number of ScreenSourceReader::read_frame calls currently in flight.
    // Used by render.cpp to suppress the ungenerated marker during capture.
    std::atomic<int> active_screen_captures{0};

    // Full path to the loaded .aup2 project file, or empty if unsaved.
    std::wstring project_path;
};

Context& context();

void init_context(HOST_APP_TABLE* host);
void shutdown_context();

void set_project_path(std::wstring_view path);
std::wstring get_project_path();

void set_log_handle(LOG_HANDLE* handle);
void set_config_handle(CONFIG_HANDLE* handle);
void set_cache_handle(CACHE_HANDLE* handle);

// Application data folder from CONFIG_HANDLE, or the temp folder when
// no config handle is available. Always ends without a separator.
std::filesystem::path app_data_dir();
// Plugin data folder: <app data>\Plugin\scenemosh
std::filesystem::path plugin_data_dir();
// Default cache folder: <app data>\Plugin\scenemosh\cache
std::filesystem::path default_cache_dir();
// Default FFglitch tool folder: <app data>\Plugin\scenemosh\ffglitch
std::filesystem::path default_tools_dir();
// The folder item value (empty = default) resolved to a real folder.
std::filesystem::path resolve_cache_dir(std::wstring_view folder_item);

// Check if FFglitch exists; if not, ask the user with a confirmation dialog.
// Returns true if tools exist or user consents to download, false if declined.
bool confirm_ffglitch_download(HWND parent = nullptr);

// Submit a job to the generator, creating it first when needed.
// tools must already be set; returns false (and logs) otherwise.
bool submit_to_generator(Job job);

// Stop the running job (if any) and drop queued jobs. Also marks
// cancel_pending so a detached FFglitch-ensure thread drops its job
// instead of submitting it after the download.
void cancel_generator();

// Ensure FFglitch tools exist, then submit the job. When the tools are
// already known this submits immediately; otherwise a detached thread
// downloads them (ensure_ffglitch) and submits afterwards, so the UI
// thread never blocks on a ~40MB download.
void ensure_tools_and_submit(Job job, std::filesystem::path tools_dir);

// Delete every file in the default and project cache folders,
// except files recorded as placed on the timeline (see
// record_placed_file) and except while a generation is running.
// Returns the number of removed files and locked files (in use by
// AviUtl2). busy is true when the clear was skipped because a
// generation is running (L17).
struct ClearCacheResult {
    std::size_t removed = 0;
    std::size_t locked = 0;
    std::size_t kept = 0; // placed files that were not deleted (M7)
    bool busy = false;
};
ClearCacheResult clear_all_cache(const std::filesystem::path& extra_dir = {});

// Detect the FFglitch tool versions once per session when they are
// still "unknown" (H2): after reopening a project, the tools on disk
// are found and their versions stored, so the cache file names the
// render thread rebuilds match the ones generation wrote. Runs at
// most once; a later call returns immediately.
// When async is true (e.g. from the render thread), detection runs in
// a background thread so rendering is never blocked.
void refresh_tool_versions_once(bool async = false);

// Placed-file registry (H3-b): every file the panel places on the
// timeline is appended to <app data>\scenemosh\placed_files.txt.
// The "delete unused cache" sweep treats a listed file as in use,
// so a placed clip's source survives even when the host's object
// alias does not name the file. Stale entries only keep a file that
// would otherwise be deleted; they never delete anything.
std::filesystem::path placed_files_path();
// Normalized key of one placed file (absolute, case-insensitive on
// Windows), for set membership tests.
std::string placed_file_key(const std::filesystem::path& file);
void record_placed_file(const std::filesystem::path& file);
std::unordered_set<std::string> placed_file_set();

// Remember that this layer contained a framebuffer object.
void remember_rejected_layer(int layer);
bool is_rejected_layer(int layer);

} // namespace hybrid::plugin
