// context.cpp — see context.hpp.

#include "context.hpp"

#include <windows.h>

#include <cctype>
#include <fstream>
#include <thread>

#include "cache_index.hpp"
#include "downloader.hpp"
#include "ffglitch.hpp"
#include "sdk_logger.hpp"
#include "util.hpp"

namespace hybrid::plugin {

void clear_render_caches();

Context& context() {
    static Context instance;
    return instance;
}

void init_context(HOST_APP_TABLE* host) {
    Context& ctx = context();
    ctx.host = host;
    if (host != nullptr) ctx.edit = host->create_edit_handle();
}

void shutdown_context() {
    Context& ctx = context();
    // M4: mark shutdown first, so a detached ensure thread drops its
    // jobs instead of creating a new Generator after this reset.
    ctx.shutting_down.store(true);
    {
        std::lock_guard<std::mutex> lock(ctx.mutex);
        ctx.generator.reset(); // joins the worker thread
        ctx.tools.reset();
    }
    ctx.edit = nullptr;
    ctx.host = nullptr;
    ctx.log_handle = nullptr;
    ctx.config = nullptr;
    ctx.cache = nullptr;
}

void set_log_handle(LOG_HANDLE* handle) {
    context().log_handle = handle;
    sdk_logger().set_handle(handle);
}

void set_config_handle(CONFIG_HANDLE* handle) {
    context().config = handle;
}

void set_cache_handle(CACHE_HANDLE* handle) {
    context().cache = handle;
}

std::filesystem::path app_data_dir() {
    Context& ctx = context();
    if (ctx.config != nullptr && ctx.config->app_data_path != nullptr &&
        ctx.config->app_data_path[0] != L'\0') {
        return std::filesystem::path(ctx.config->app_data_path);
    }
    wchar_t temp[MAX_PATH];
    const DWORD len = ::GetTempPathW(MAX_PATH, temp);
    if (len == 0 || len >= MAX_PATH) return std::filesystem::path(L".");
    std::filesystem::path dir(temp);
    // GetTempPathW ends with a separator; drop it for tidy joins.
    const std::wstring s = dir.wstring();
    if (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) {
        return std::filesystem::path(s.substr(0, s.size() - 1));
    }
    return dir;
}

std::filesystem::path plugin_data_dir() {
    return app_data_dir() / L"Plugin" / L"scenemosh";
}

std::filesystem::path default_cache_dir() {
    return plugin_data_dir() / L"cache";
}

std::filesystem::path default_tools_dir() {
    return plugin_data_dir() / L"ffglitch";
}

void set_project_path(std::wstring_view path) {
    std::lock_guard<std::mutex> lock(context().mutex);
    if (context().project_path != path) {
        context().rejected_layers.clear();
    }
    context().project_path = std::wstring(path);
}

std::wstring get_project_path() {
    std::lock_guard<std::mutex> lock(context().mutex);
    return context().project_path;
}

std::filesystem::path resolve_cache_dir(std::wstring_view folder_item) {
    if (!folder_item.empty()) {
        return std::filesystem::path(folder_item);
    }
    const std::wstring proj = get_project_path();
    if (!proj.empty()) {
        std::filesystem::path p(proj);
        if (p.has_parent_path()) {
            return p.parent_path() / L"scenemosh_cache";
        }
    }
    return default_cache_dir();
}

bool confirm_ffglitch_download(HWND parent) {
    const std::filesystem::path tools_dir = default_tools_dir();
    if (find_ffglitch(tools_dir).has_value()) {
        return true;
    }
    const std::wstring msg =
        L"SceneMosh の実行には FFglitch (ffgac.exe / ffedit.exe) が必要です。\n\n"
        L"公式サイト (https://ffglitch.org/) から自動ダウンロード（約40MB）を行いますか？\n\n"
        L"※「いいえ」を選んだ場合、生成は中止されます。\n"
        L"手動で配置したい場合は、以下のフォルダに ffgac.exe と ffedit.exe を配置してください：\n" +
        tools_dir.wstring();
    const int ret = MessageBoxW(
        parent, msg.c_str(), L"SceneMosh - FFglitch ダウンロード確認",
        MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON1);
    return ret == IDYES;
}

void cancel_generator() {
    Context& ctx = context();
    ctx.cancel_pending.store(true);
    std::lock_guard<std::mutex> lock(ctx.mutex);
    if (ctx.generator != nullptr) ctx.generator->cancel();
}

bool submit_to_generator(Job job) {
    Context& ctx = context();
    if (ctx.shutting_down.load()) {
        if (job.finished) {
            JobResult result;
            result.cancelled = true;
            result.error = "plugin is shutting down";
            job.finished(result);
        }
        return false;
    }
    std::lock_guard<std::mutex> lock(ctx.mutex);
    if (!ctx.tools.has_value()) {
        log_error(&sdk_logger(), "FFglitch tools are not ready yet");
        return false;
    }
    if (ctx.generator == nullptr) {
        ctx.generator =
            std::make_unique<Generator>(*ctx.tools, &sdk_logger());
    }
    ctx.generator->submit(std::move(job));
    return true;
}

void ensure_tools_and_submit(Job job, std::filesystem::path tools_dir) {
    Context& ctx = context();
    if (ctx.shutting_down.load()) {
        if (job.finished) {
            JobResult result;
            result.cancelled = true;
            result.error = "plugin is shutting down";
            job.finished(result);
        }
        return;
    }
    // A new submission supersedes an earlier cancel.
    ctx.cancel_pending.store(false);
    enum class SubmitOutcome { Submitted, Queued, ShutdownDrop, StartEnsure };
    SubmitOutcome outcome = SubmitOutcome::StartEnsure;
    {
        std::lock_guard<std::mutex> lock(ctx.mutex);
        if (ctx.tools.has_value()) {
            // M4: shutdown may have begun since the entry check;
            // never create or use a Generator after that.
            if (ctx.shutting_down.load()) {
                outcome = SubmitOutcome::ShutdownDrop;
            } else {
                if (ctx.generator == nullptr) {
                    ctx.generator =
                        std::make_unique<Generator>(*ctx.tools, &sdk_logger());
                }
                ctx.generator->submit(std::move(job));
                outcome = SubmitOutcome::Submitted;
            }
        } else if (ctx.ensuring_tools.load()) {
            // A download is already running: queue behind it instead
            // of dropping the job. (The old code logged "job ignored"
            // here, so the job's finished callback never fired and a
            // caller counting on it would wait forever.)
            ctx.queued_jobs.push_back(std::move(job));
            outcome = SubmitOutcome::Queued;
        } else {
            ctx.ensuring_tools.store(true);
        }
    }
    if (outcome == SubmitOutcome::Submitted ||
        outcome == SubmitOutcome::Queued) {
        return;
    }
    if (outcome == SubmitOutcome::ShutdownDrop) {
        // Finished callbacks must not run while ctx.mutex is held.
        if (job.finished) {
            JobResult result;
            result.cancelled = true;
            result.error = "plugin is shutting down";
            job.finished(result);
        }
        return;
    }

    std::thread([job = std::move(job), tools_dir = std::move(tools_dir)]() mutable {
        Context& ctx = context();
        // Report a result for a job that will not run, so its
        // finished callback still fires exactly once.
        auto drop_job = [](Job& j, bool cancelled, const std::string& error) {
            if (j.finished) {
                JobResult result;
                result.cancelled = cancelled;
                result.error = error;
                j.finished(result);
            }
        };
        auto drop_queued = [&](bool cancelled, const std::string& error) {
            std::vector<Job> queued;
            {
                // M3: swap the queue and clear ensuring_tools in the
                // same lock. Clearing it outside the lock used to let
                // another thread queue a job in between, which nobody
                // then processed.
                std::lock_guard<std::mutex> lock(ctx.mutex);
                queued.swap(ctx.queued_jobs);
                ctx.ensuring_tools.store(false);
            }
            for (Job& q : queued) drop_job(q, cancelled, error);
        };
        if (ctx.cancel_pending.load()) {
            drop_job(job, true, "cancelled before start");
            drop_queued(true, "cancelled before start");
            return;
        }
        const bool ok = ensure_ffglitch(tools_dir, &sdk_logger());
        if (!ok) {
            log_error(&sdk_logger(),
                      "FFglitch download failed; see the log above");
            drop_job(job, false, "FFglitch download failed");
            drop_queued(false, "FFglitch download failed");
            return;
        }
        const std::optional<FFglitchPaths> tools = find_ffglitch(tools_dir);
        if (!tools.has_value()) {
            log_error(&sdk_logger(), "FFglitch tools not found after download");
            drop_job(job, false, "FFglitch tools not found after download");
            drop_queued(false, "FFglitch tools not found after download");
            return;
        }
        std::vector<Job> queued;
        bool drop_for_shutdown = false;
        bool drop_for_cancel = false;
        {
            std::lock_guard<std::mutex> lock(ctx.mutex);
            ctx.tools = tools;
            ctx.ffgac_version =
                detect_tool_version(tools->ffgac).value_or("unknown");
            ctx.ffedit_version =
                detect_tool_version(tools->ffedit).value_or("unknown");
            queued.swap(ctx.queued_jobs);
            ctx.ensuring_tools.store(false);
            // M4: never create or touch Generator after shutdown began.
            // Submit while holding ctx.mutex so shutdown_context()
            // cannot reset ctx.generator concurrently (Use-After-Free).
            if (ctx.shutting_down.load()) {
                drop_for_shutdown = true;
            } else if (ctx.cancel_pending.load()) {
                drop_for_cancel = true;
            } else {
                if (ctx.generator == nullptr) {
                    ctx.generator =
                        std::make_unique<Generator>(*ctx.tools, &sdk_logger());
                }
                ctx.generator->submit(std::move(job));
                for (Job& q : queued) ctx.generator->submit(std::move(q));
                queued.clear();
            }
        }
        if (drop_for_shutdown) {
            drop_job(job, true, "plugin is shutting down");
            for (Job& q : queued) drop_job(q, true, "plugin is shutting down");
            return;
        }
        if (drop_for_cancel) {
            drop_job(job, true, "cancelled before start");
            for (Job& q : queued) drop_job(q, true, "cancelled before start");
            return;
        }
    }).detach();
}

ClearCacheResult clear_all_cache(const std::filesystem::path& extra_dir) {
    Context& ctx = context();
    ClearCacheResult res;
    {
        // L17: never sweep files a running job is writing (.part) or
        // about to reuse (cache-hit reads). The panel reports this
        // as "skipped because a generation is running".
        std::lock_guard<std::mutex> lock(ctx.mutex);
        if (ctx.generator != nullptr && ctx.generator->busy()) {
            res.busy = true;
            log_warning(&sdk_logger(),
                        "cache clear skipped: a generation is running");
            return res;
        }
    }
    // M7: files the panel placed on the timeline are never deleted
    // here, even when nothing on the timeline references them by
    // alias any more.
    const std::unordered_set<std::string> placed = placed_file_set();
    std::vector<std::filesystem::path> dirs = {default_cache_dir()};
    const std::filesystem::path proj_cache = resolve_cache_dir({});
    if (proj_cache != dirs.front()) {
        dirs.push_back(proj_cache);
    }
    if (!extra_dir.empty()) {
        bool already = false;
        for (const auto& d : dirs) {
            if (d == extra_dir) {
                already = true;
                break;
            }
        }
        if (!already) dirs.push_back(extra_dir);
    }
    for (const auto& dir : dirs) {
        std::error_code ec;
        if (!std::filesystem::exists(dir, ec)) continue;
        for (auto it = std::filesystem::directory_iterator(dir, ec);
             !ec && it != std::filesystem::directory_iterator();
             it.increment(ec)) {
            const std::filesystem::path p = it->path();
            const std::wstring fname = p.filename().wstring();
            const bool is_part_js =
                fname.size() > 12 &&
                fname.compare(fname.size() - 12, 12, L".part.mp4.js") == 0;
            if (p.extension() == L".mp4" || p.extension() == L".part" ||
                p.stem().extension() == L".part" || is_part_js) {
                if (placed.count(placed_file_key(p)) != 0) {
                    ++res.kept;
                    continue;
                }
                // L13: a fresh error_code per file; reusing one across
                // iterations mis-counted "locked" files when an
                // earlier error survived a later success.
                std::error_code rec;
                if (std::filesystem::remove(p, rec)) {
                    ++res.removed;
                } else if (rec) {
                    ++res.locked;
                }
            }
        }
    }
    if (res.locked > 0) {
        log_warning(&sdk_logger(), format_string("cache cleared: %zu file(s) removed (%zu file(s) in use by AviUtl2, %zu placed file(s) kept)",
                                                 res.removed, res.locked, res.kept));
    } else {
        log_info(&sdk_logger(), format_string("cache cleared: %zu file(s) removed (%zu placed file(s) kept)",
                                              res.removed, res.kept));
    }
    // Prune entries from placed_files.txt whose files no longer exist on disk
    // so the list does not grow unboundedly across sessions.
    {
        std::lock_guard<std::mutex> lock(ctx.mutex);
        const std::filesystem::path list_path = placed_files_path();
        std::ifstream in(list_path);
        if (in) {
            std::vector<std::string> kept_lines;
            bool pruned = false;
            std::string line;
            while (std::getline(in, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;
                std::error_code ec;
                const bool exists = std::filesystem::exists(
                    std::filesystem::path(utf8_to_wide(line)), ec);
                // Keep the entry if exists() errored (e.g. disconnected drive
                // or permission denied) so we never drop a valid record.
                if (exists || ec) {
                    kept_lines.push_back(std::move(line));
                } else {
                    pruned = true;
                }
            }
            in.close();
            if (pruned) {
                std::ofstream out(list_path, std::ios::trunc);
                for (const std::string& l : kept_lines) {
                    out << l << '\n';
                }
            }
        }
    }
    clear_render_caches();
    return res;
}

void refresh_tool_versions_once(bool async) {
    Context& ctx = context();
    if (ctx.shutting_down.load()) return;
    std::optional<FFglitchPaths> tools;
    {
        std::lock_guard<std::mutex> lock(ctx.mutex);
        if (ctx.version_detection_attempted) return;
        tools = ctx.tools;
        if (!tools.has_value()) {
            // No generation has run yet this session (e.g. the
            // project was just reopened): the tools on disk are
            // enough to detect the versions from.
            tools = find_ffglitch(default_tools_dir());
        }
        if (!tools.has_value()) return; // nothing to detect from yet
        ctx.version_detection_attempted = true;
    }
    auto run_detect = [tools]() {
        Context& c = context();
        if (c.shutting_down.load()) return;
        const std::string ffgac =
            detect_tool_version(tools->ffgac).value_or("unknown");
        const std::string ffedit =
            detect_tool_version(tools->ffedit).value_or("unknown");
        if (c.shutting_down.load()) return;
        {
            std::lock_guard<std::mutex> lock(c.mutex);
            if (!c.tools.has_value()) c.tools = tools;
            c.ffgac_version = ffgac;
            c.ffedit_version = ffedit;
        }
        clear_render_caches();
    };
    if (async) {
        std::thread(std::move(run_detect)).detach();
        return;
    }
    // Detect without the mutex held: each call spawns a process
    // (up to 5 s). This runs at most once per session.
    run_detect();
}

std::filesystem::path placed_files_path() {
    return plugin_data_dir() / L"placed_files.txt";
}

std::string placed_file_key(const std::filesystem::path& file) {
    std::error_code ec;
    std::filesystem::path abs = std::filesystem::absolute(file, ec);
    if (ec) abs = file;
    std::string key = wide_to_utf8(abs.lexically_normal().wstring());
#ifdef _WIN32
    for (char& c : key) {
        c = static_cast<char>(
            std::tolower(static_cast<unsigned char>(c)));
    }
#endif
    return key;
}

void record_placed_file(const std::filesystem::path& file) {
    const std::string key = placed_file_key(file);
    if (key.empty()) return;
    std::lock_guard<std::mutex> lock(context().mutex);
    const std::filesystem::path path = placed_files_path();
    {
        std::ifstream in(path);
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line == key) return;
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::app);
    if (out) out << key << '\n';
}

std::unordered_set<std::string> placed_file_set() {
    std::lock_guard<std::mutex> lock(context().mutex);
    std::unordered_set<std::string> out;
    std::ifstream in(placed_files_path());
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) out.insert(line);
    }
    return out;
}

void remember_rejected_layer(int layer) {
    std::lock_guard<std::mutex> lock(context().mutex);
    context().rejected_layers.insert(layer);
}

bool is_rejected_layer(int layer) {
    std::lock_guard<std::mutex> lock(context().mutex);
    return context().rejected_layers.count(layer) != 0;
}

} // namespace hybrid::plugin
