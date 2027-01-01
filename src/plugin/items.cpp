// items.cpp — see items.hpp.

#include "items.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstring>
#include <unordered_set>

#include "cache_index.hpp"
#include "context.hpp"
#include "sdk_logger.hpp"
#include "sdk_source_reader.hpp"
#include "settings.hpp"
#include "util.hpp"

namespace hybrid::plugin {

void clear_render_caches();

namespace {

// ---------------------------------------------------------------------
// Item definitions (values are the defaults for a new object).
// ---------------------------------------------------------------------

FILTER_ITEM_GROUP group_source{L"参照"};
FILTER_ITEM_SELECT::ITEM ref_mode_list[] = {
    {L"レイヤー参照", 0},
    {L"画面キャプチャ", 1},
    {nullptr, 0}};
FILTER_ITEM_GROUP group_effect{L"エフェクト"};
FILTER_ITEM_SELECT::ITEM preset_list[] = {
    {L"MV増幅", 0},
    {L"MV固定", 1},
    {L"MVランダム", 2},
    {L"データモッシュ", 3},
    {L"MV差分ドリフト", 4},
    {L"ズーム", 5},
    {L"シアー", 6},
    {L"シフト", 7},
    {L"スライス", 8},
    {L"スメア", 9},
    {L"バイブレート", 10},
    {L"ミラー", 11},
    {L"シャッフル", 12},
    {L"バッファ", 13},
    {L"ディレイ", 14},
    {L"ストップ", 15},
    {L"シンク", 16},
    {L"流体", 17},
    {L"波紋", 18},
    {L"重力", 19},
    {L"モーション転送", 20},
    {nullptr, 0}};
FILTER_ITEM_GROUP group_cache{L"キャッシュ"};
FILTER_ITEM_GROUP group_end{L""};

} // namespace

FILTER_ITEM_SELECT ref_mode_item{L"参照モード", 0, ref_mode_list};
FILTER_ITEM_TRACK ref_layer_item{L"参照レイヤー", 1, 1, 100};
FILTER_ITEM_TRACK frame_offset_item{L"フレームオフセット", 0, -600, 600};
// Lead-in / lead-out around the object's own span (design doc
// section 25): the generation reads the previous clip's frames
// before the object's start, so the motion vectors cross the cut.
// Both default to 30; 0 means no lead-in / lead-out.
FILTER_ITEM_TRACK before_frames_item{L"繋ぎ目前(f)", 30, 0, 600};
FILTER_ITEM_TRACK after_frames_item{L"繋ぎ目後(f)", 30, 0, 600};
FILTER_ITEM_CHECK match_object_length_item{L"オブジェクト長に合わせる", false};
FILTER_ITEM_SELECT preset_item{L"プリセット", 0, preset_list};
FILTER_ITEM_TRACK strength_item{L"強度", 50, 0, 100};
FILTER_ITEM_TRACK seed_item{L"seed", 0, 0, 100000};
FILTER_ITEM_TRACK angle_item{L"角度", 0, 0, 360, 1.0};
FILTER_ITEM_CHECK suppress_iframe_item{L"Iフレーム抑制", true};
FILTER_ITEM_FOLDER cache_folder_item{L"キャッシュフォルダ", L""};
FILTER_ITEM_CHECK export_mp4_item{L"MP4書き出し", false};
// File path, like the panel's "ffmpeg.exe の場所" edit (design
// doc P8): the panel used to take a file path while this item took
// a folder. The file filter offers ffmpeg.exe.
FILTER_ITEM_FILE ffmpeg_file_item{
    L"ffmpeg.exe の場所", L"",
    L"ffmpeg.exe\0ffmpeg.exe\0実行ファイル (*.exe)\0*.exe\0"};
FILTER_ITEM_CHECK passthrough_item{L"素通し表示", false};
FILTER_ITEM_CHECK show_marker_item{L"未生成マークを表示", true};
FILTER_ITEM_DATA<InstanceData> instance_data_item{L"データ"};
FILTER_ITEM_BUTTON generate_button{L"生成", &on_generate_button};
FILTER_ITEM_BUTTON glitch_only_button{L"グリッチのみ再適用",
                                     &on_glitch_only_button};
FILTER_ITEM_BUTTON delete_cache_button{L"このキャッシュを削除",
                                       &on_delete_cache_button};
FILTER_ITEM_BUTTON delete_unused_button{L"未使用キャッシュを削除",
                                        &on_delete_unused_button};

void* filter_items[] = {
    &group_source,
    &ref_mode_item,
    &ref_layer_item,
    &frame_offset_item,
    &before_frames_item,
    &after_frames_item,
    &match_object_length_item,
    &group_effect,
    &preset_item,
    &strength_item,
    &seed_item,
    &angle_item,
    &suppress_iframe_item,
    &group_cache,
    &cache_folder_item,
    &export_mp4_item,
    &ffmpeg_file_item,
    &passthrough_item,
    &show_marker_item,
    &instance_data_item,
    &generate_button,
    &glitch_only_button,
    &delete_cache_button,
    &delete_unused_button,
    &group_end,
    nullptr,
};

std::string make_uid(std::int64_t effect_id) {
    static std::atomic<unsigned> counter{0};
    const unsigned n = counter.fetch_add(1);
    return format_string("ffglitch-%llx-%04x",
                         static_cast<unsigned long long>(effect_id),
                         n & 0xffff);
}

std::string read_uid(EDIT_SECTION* edit, OBJECT_HANDLE object,
                     EFFECT_HANDLE effect, std::int64_t effect_id) {
    if (edit != nullptr && effect != nullptr) {
        InstanceData data{};
        const int got =
            edit->get_effect_data_value(effect, L"データ", &data, sizeof(data));
        if (got == sizeof(data) && data.uid[0] != '\0') {
            return std::string(data.uid);
        }
        // No uid persisted yet. Generate one and try to persist it, so
        // the next render pass reads the same uid instead of making
        // its own (a mismatch would make the cache unfindable).
        const std::string uid = make_uid(effect_id);
        InstanceData fresh{};
        const std::size_t to_copy = std::min(uid.size(), sizeof(fresh.uid) - 1);
        std::memcpy(fresh.uid, uid.data(), to_copy);
        fresh.uid[to_copy] = '\0';
        if (!edit->set_effect_data_value(effect, L"データ", &fresh,
                                         sizeof(fresh))) {
            log_warning(&sdk_logger(),
                        "could not persist the cache uid; the cache may "
                        "be unfindable until the object has rendered once");
        }
        return uid;
    }
    (void)object;
    return make_uid(effect_id);
}

namespace {

// Clamp a lead-in / lead-out item value to its 0..600 range.
std::int64_t clamp_span_frames(std::int64_t v) {
    return std::clamp<std::int64_t>(v, 0, 600);
}

} // namespace

std::int64_t media_before_frames() {
    if (match_object_length_item.value) return 0;
    return clamp_span_frames(
        static_cast<std::int64_t>(before_frames_item.value));
}

std::int64_t media_after_frames() {
    if (match_object_length_item.value) return 0;
    return clamp_span_frames(
        static_cast<std::int64_t>(after_frames_item.value));
}

std::int64_t media_actual_before_frames(const OBJECT_INFO& object) {
    const std::int64_t start = std::max<std::int64_t>(0, object.frame_s);
    return std::min<std::int64_t>(start, media_before_frames());
}

Interval media_object_interval(const OBJECT_INFO& object) {
    Interval in;
    in.start_frame =
        std::max<std::int64_t>(0, object.frame_s - media_before_frames());
    in.end_frame = object.frame_e + media_after_frames();
    return in;
}

namespace {

// Snapshot the current item values into a core Settings value.
// ref_layer is shown 1-based in the UI and converted to the SDK's
// 0-based layer number here.
Settings build_settings(const EDIT_INFO& info, const OBJECT_INFO& object,
                        std::string uid,
                        std::filesystem::path cache_dir) {
    Settings s;
    s.uid = std::move(uid);
    s.ref_mode = ref_mode_item.value == 1 ? RefMode::Screen : RefMode::Layer;
    s.ref_layer = static_cast<int>(ref_layer_item.value) - 1;
    s.frame_offset = static_cast<std::int64_t>(frame_offset_item.value);
    // L9: a corrupt project can hold a preset index outside 0..20;
    // casting it blindly used to generate an empty glitch script
    // that ffedit passed through as a silent "success". Fall back
    // to Amplify and say so.
    PresetId preset = PresetId::Amplify;
    if (!preset_from_index(preset_item.value, preset)) {
        log_warning(&sdk_logger(),
                    format_string("invalid preset index %d; using MV増幅",
                                  static_cast<int>(preset_item.value)));
    }
    s.preset = preset;
    s.strength = static_cast<int>(strength_item.value);
    s.seed = static_cast<std::uint32_t>(seed_item.value);
    s.angle = static_cast<int>(angle_item.value);
    s.suppress_iframe = suppress_iframe_item.value;
    s.export_mp4 = export_mp4_item.value;
    s.cache_dir = std::move(cache_dir);
    s.width = info.width;
    s.height = info.height;
    s.fps_num = info.rate;
    s.fps_den = info.scale;
    s.interval = media_object_interval(object);
    const std::int64_t before = media_actual_before_frames(object);
    s.cut_offset = (before > 0) ? before : -1;
    s.normalize();
    return s;
}

// The object whose panel the button belongs to. get_focus_object()
// returns the object selected in the settings window; fall back to
// the first selected object on the timeline.
OBJECT_HANDLE button_object(EDIT_SECTION* edit) {
    if (edit == nullptr) return nullptr;
    OBJECT_HANDLE object = edit->get_focus_object();
    if (object != nullptr) return object;
    if (edit->get_selected_object_num() > 0) {
        return edit->get_selected_object(0);
    }
    return nullptr;
}

// Where ffmpeg.exe comes from for the export step (design doc
// section 10, P8). The item holds the ffmpeg.exe file path itself,
// like the panel's edit; when empty, the bare name is used so
// Windows searches PATH. ffmpeg.exe is never bundled. When it
// cannot be found, the export step fails with an error and the
// cache MP4 is kept (see generator.cpp).
// Old projects stored a folder here (the item used to be
// "ffmpegフォルダ"); a stored folder still works by appending
// ffmpeg.exe to it.
std::filesystem::path resolve_ffmpeg_exe() {
    if (ffmpeg_file_item.value != nullptr &&
        ffmpeg_file_item.value[0] != L'\0') {
        std::filesystem::path p(ffmpeg_file_item.value);
        std::error_code ec;
        if (std::filesystem::is_directory(p, ec)) {
            return p / L"ffmpeg.exe";
        }
        return p;
    }
    return std::filesystem::path(L"ffmpeg.exe");
}

void submit_generation(EDIT_SECTION* edit, bool glitch_only) {
    Context& ctx = context();
    if (ctx.edit == nullptr) {
        log_error(&sdk_logger(), "edit handle is not ready");
        return;
    }
    OBJECT_HANDLE object = button_object(edit);
    if (object == nullptr) {
        log_error(&sdk_logger(),
                  "generation: no SceneMosh object is selected");
        return;
    }
    EFFECT_HANDLE effect = edit->find_effect(object, L"SceneMosh");
    if (effect == nullptr) {
        log_error(&sdk_logger(),
                  "generation: SceneMosh effect not found on the object");
        return;
    }
    const OBJECT_LAYER_FRAME lf = edit->get_object_layer_frame(object);
    // The effect id is only known in func_proc_video; here the uid
    // seed is the object handle. The persisted uid (from the data
    // item) is preferred whenever it has been written, by a render
    // pass or by read_uid() itself.
    const std::string uid = read_uid(
        edit, object, effect,
        static_cast<std::int64_t>(
            reinterpret_cast<std::uintptr_t>(object)));

    EDIT_INFO info{};
    ctx.edit->get_edit_info(&info, sizeof(info));
    if (info.width <= 0 || info.height <= 0) {
        log_error(&sdk_logger(), "generation: scene size is unknown");
        return;
    }
    if (!confirm_ffglitch_download(nullptr)) {
        log_warning(&sdk_logger(), "generation: FFglitch download declined by user");
        return;
    }

    // Scene-relative interval of this object, for hashing and reading.
    OBJECT_INFO fake{};
    fake.frame_s = lf.start;
    fake.frame_e = lf.end;
    const std::filesystem::path cache_dir =
        resolve_cache_dir(cache_folder_item.value == nullptr
                              ? std::wstring_view{}
                              : std::wstring_view(cache_folder_item.value));
    Settings settings = build_settings(info, fake, uid, cache_dir);
    if (!settings.normalize()) {
        log_error(&sdk_logger(), "generation: invalid settings (uid)");
        return;
    }

    const int ref_layer = settings.ref_layer;
    if (settings.ref_mode == RefMode::Layer) {
        if (is_rejected_layer(ref_layer)) {
            log_error(&sdk_logger(),
                      format_string("generation: layer %d was rejected "
                                    "because it contains a framebuffer "
                                    "object",
                                    ref_layer + 1));
            return;
        }
        if (layer_has_framebuffer(edit, ref_layer,
                                  static_cast<int>(settings.interval.start_frame),
                                  static_cast<int>(settings.interval.end_frame))) {
            remember_rejected_layer(ref_layer);
            log_error(&sdk_logger(),
                      format_string("generation: layer %d contains a "
                                    "framebuffer object; generation refused",
                                    ref_layer + 1));
            return;
        }
    }

    const std::int64_t count = settings.interval.frame_count();
    log_info(&sdk_logger(),
             format_string("generation: frames %lld..%lld (%lld frames)",
                           static_cast<long long>(settings.interval.start_frame),
                           static_cast<long long>(settings.interval.end_frame),
                           static_cast<long long>(count)));
    std::shared_ptr<IFrameProvider> provider;
    if (!glitch_only) {
        if (settings.ref_mode == RefMode::Layer) {
            provider = std::make_shared<LayerSourceReader>(
                ctx.edit, ref_layer,
                settings.interval.start_frame + settings.frame_offset, count,
                settings.width, settings.height, &sdk_logger());
        } else {
            log_warning(&sdk_logger(),
                        "generation: 画面キャプチャモードを使用します。"
                        "AviUtl2 本体の仕様によりプレビュー位置のフレームが固定出力される場合があります。"
                        "意図しない結果になる場合はレイヤー参照モードを使用してください。");
            provider = std::make_shared<ScreenSourceReader>(
                ctx.edit,
                settings.interval.start_frame + settings.frame_offset, count,
                settings.width, settings.height, &sdk_logger());
        }
    }

    Job job;
    job.settings = settings;
    job.glitch_only = glitch_only;
    job.provider = provider;
    if (settings.export_mp4) {
        job.ffmpeg_exe = resolve_ffmpeg_exe();
    }
    job.progress = [](double progress, const std::string& stage) {
        // Log at 10% steps only; per-frame logging would flood the log.
        static thread_local double last_logged = -1.0;
        const double stepped =
            static_cast<double>(static_cast<int>(progress * 10.0)) / 10.0;
        if (stepped != last_logged) {
            last_logged = stepped;
            log_info(&sdk_logger(),
                     format_string("generating %s: %d%%", stage.c_str(),
                                   static_cast<int>(stepped * 100.0)));
        }
    };
    job.finished = [](const JobResult& result) {
        if (result.ok) {
            log_info(&sdk_logger(),
                     "generation done: " +
                         wide_to_utf8(result.glitch_path.wstring()) +
                         " (move the cursor to refresh the preview)");
        } else if (result.cancelled) {
            log_info(&sdk_logger(), "generation cancelled");
        } else {
            log_error(&sdk_logger(),
                      "generation failed at " + result.stage + ": " +
                          result.error);
        }
    };

    {
        std::lock_guard<std::mutex> lock(ctx.mutex);
        if (ctx.generator != nullptr && ctx.generator->busy()) {
            log_info(&sdk_logger(), "a job is already running; queued");
        }
    }
    ensure_tools_and_submit(std::move(job), default_tools_dir());
    log_info(&sdk_logger(), glitch_only
                                 ? "glitch-only job submitted"
                                 : "generation job submitted");
}

void delete_cache_for_uid(const std::string& uid,
                          const std::filesystem::path& cache_dir) {
    std::vector<std::filesystem::path> dirs = {default_cache_dir()};
    if (cache_dir != dirs.front()) dirs.push_back(cache_dir);

    std::size_t removed = 0;
    std::size_t locked = 0;

    for (const auto& dir : dirs) {
        std::error_code ec;
        if (!std::filesystem::exists(dir, ec)) continue;
        CacheIndex index(dir);
        for (const CacheEntry& entry : index.list()) {
            if (entry.uid == uid) {
                // L13: a fresh error_code per file; a reused one kept
                // an earlier error and mis-counted "locked" files.
                std::error_code rec;
                if (std::filesystem::remove(entry.path, rec)) {
                    ++removed;
                } else if (rec) {
                    ++locked;
                }
            }
        }
        // Also sweep any leftovers starting with "<uid>-" (such as .part files or unregistered files)
        const std::string prefix = uid + "-";
        for (auto it = std::filesystem::directory_iterator(dir, ec);
             !ec && it != std::filesystem::directory_iterator();
             it.increment(ec)) {
            const std::string name =
                wide_to_utf8(it->path().filename().wstring());
            if (name.rfind(prefix, 0) == 0) {
                std::error_code rec;
                if (std::filesystem::remove(it->path(), rec)) {
                    ++removed;
                } else if (rec) {
                    ++locked;
                }
            }
        }
    }
    clear_render_caches();

    if (locked > 0) {
        log_warning(&sdk_logger(), format_string("deleted %zu cache file(s) for %s (%zu file(s) in use by AviUtl2)",
                                                 removed, uid.c_str(), locked));
    } else {
        log_info(&sdk_logger(), format_string("deleted %zu cache file(s) for %s",
                                              removed, uid.c_str()));
    }
}

} // namespace

void on_generate_button(EDIT_SECTION* edit) {
    submit_generation(edit, false);
}

void on_glitch_only_button(EDIT_SECTION* edit) {
    submit_generation(edit, true);
}

void on_delete_cache_button(EDIT_SECTION* edit) {
    OBJECT_HANDLE object = button_object(edit);
    if (object == nullptr) {
        log_error(&sdk_logger(), "delete cache: no object selected");
        return;
    }
    std::string uid;
    EFFECT_HANDLE effect = edit->find_effect(object, L"SceneMosh");
    if (effect != nullptr) {
        uid = read_uid(
            edit, object, effect,
            static_cast<std::int64_t>(
                reinterpret_cast<std::uintptr_t>(object)));
    } else {
        // Check if this is a video object referencing a cache file
        LPCSTR alias = edit->get_object_alias(object);
        if (alias != nullptr) {
            std::string alias_str(alias);
            std::string alias_lower = alias_str;
            for (char& c : alias_lower) {
                c = static_cast<char>(
                    std::tolower(static_cast<unsigned char>(c)));
            }
            // Search all occurrences of panel- or ffglitch- (a parent folder
            // name might contain the same substring).
            for (const std::string prefix : {"panel-", "ffglitch-"}) {
                std::size_t search_from = 0;
                while (true) {
                    const std::size_t pos = alias_lower.find(prefix, search_from);
                    if (pos == std::string::npos) break;
                    const std::size_t dot_mp4 = alias_lower.find(".mp4", pos);
                    if (dot_mp4 != std::string::npos) {
                        const std::string full_name =
                            alias_str.substr(pos, dot_mp4 - pos);
                        auto parsed = parse_cache_filename(full_name + ".mp4");
                        if (parsed.has_value()) {
                            uid = parsed->uid;
                            break;
                        }
                    }
                    search_from = pos + prefix.size();
                }
                if (!uid.empty()) break;
            }
        }
    }

    if (uid.empty()) {
        log_error(&sdk_logger(), "delete cache: no SceneMosh or cache media object selected");
        return;
    }

    const std::filesystem::path cache_dir =
        resolve_cache_dir(cache_folder_item.value == nullptr
                              ? std::wstring_view{}
                              : std::wstring_view(cache_folder_item.value));
    delete_cache_for_uid(uid, cache_dir);
}

void on_delete_unused_button(EDIT_SECTION* edit) {
    Context& ctx = context();
    // L14: scan every folder the cache can live in — the media
    // object's folder item, the panel's project/default folder, and
    // the default folder — instead of only the media object's one.
    // Otherwise the panel's project cache was never swept.
    std::vector<std::filesystem::path> dirs = {default_cache_dir()};
    const std::filesystem::path item_cache = resolve_cache_dir(
        cache_folder_item.value == nullptr
            ? std::wstring_view{}
            : std::wstring_view(cache_folder_item.value));
    const std::filesystem::path panel_cache = resolve_cache_dir({});
    for (const std::filesystem::path& d : {item_cache, panel_cache}) {
        if (d != dirs.front() &&
            std::find(dirs.begin(), dirs.end(), d) == dirs.end()) {
            dirs.push_back(d);
        }
    }
    // H3-b: files the panel placed on the timeline, recorded at
    // placement time. The timeline-alias check below depends on the
    // host's alias data naming the file, which the SDK does not
    // guarantee; this list does not.
    const std::unordered_set<std::string> placed = placed_file_set();

    std::unordered_set<std::string> active_uids;
    std::string timeline_aliases;
    bool timeline_scanned = false;
    if (edit != nullptr && edit->info != nullptr) {
        timeline_scanned = true;
        const int max_layer = std::max(0, edit->info->layer_max);
        for (int layer = 0; layer <= max_layer; ++layer) {
            int frame = 0;
            int walked = 0;
            while (walked < 100000) {
                ++walked;
                OBJECT_HANDLE object = edit->find_object(layer, frame);
                if (object == nullptr) break;
                const OBJECT_LAYER_FRAME lf = edit->get_object_layer_frame(object);
                EFFECT_HANDLE effect = edit->find_effect(object, L"SceneMosh");
                if (effect != nullptr) {
                    InstanceData data{};
                    const int got = edit->get_effect_data_value(
                        effect, L"データ", &data, sizeof(data));
                    if (got == sizeof(data) && data.uid[0] != '\0') {
                        active_uids.insert(std::string(data.uid));
                    }
                }
                // Check if the object references a cache file (e.g. video object placed by the panel)
                LPCSTR alias = edit->get_object_alias(object);
                if (alias != nullptr && alias[0] != '\0') {
                    timeline_aliases += alias;
                    timeline_aliases += "\n";
                }
                if (lf.end < frame) break;
                frame = lf.end + 1;
            }
        }
    }

    std::size_t removed = 0;
    std::size_t locked = 0;
    bool generator_busy = false;
    {
        std::lock_guard<std::mutex> lock(ctx.mutex);
        generator_busy = ctx.generator != nullptr && ctx.generator->busy();
    }

    for (const auto& cache_dir : dirs) {
        std::error_code ec;
        if (!std::filesystem::exists(cache_dir, ec)) continue;

        CacheIndex index(cache_dir);
        const std::vector<CacheEntry> entries = index.list();

        for (const CacheEntry& entry : entries) {
            bool is_directly_used = false;
            const std::string filename =
                wide_to_utf8(entry.path.filename().wstring());
            if (!timeline_aliases.empty() &&
                timeline_aliases.find(filename) != std::string::npos) {
                // Placed clip on timeline directly referencing this MP4
                is_directly_used = true;
            } else if (active_uids.find(entry.uid) != active_uids.end()) {
                // SceneMosh media object on timeline uses this uid
                is_directly_used = true;
            } else if (placed.count(placed_file_key(entry.path)) != 0) {
                // Placed by the panel (H3-b): the alias text may not
                // name the file, but the placement record does.
                is_directly_used = true;
            }

            // H3-a: a file in use is never deleted, whatever else is
            // true about it. The old code fell through to the
            // orphan-src rule below even for in-use files.
            if (is_directly_used) continue;

            bool should_remove = false;
            if (timeline_scanned) {
                // Not referenced on the timeline
                should_remove = true;
            } else if (!entry.is_src) {
                // No timeline to check against: only drop a glitch
                // file whose source video is gone.
                const std::filesystem::path src =
                    index.src_path(entry.uid, entry.src_hash);
                std::error_code sec;
                if (!std::filesystem::exists(src, sec)) {
                    should_remove = true;
                }
            }
            if (should_remove) {
                // L13: a fresh error_code per file.
                std::error_code rec;
                if (std::filesystem::remove(entry.path, rec)) {
                    ++removed;
                } else if (rec) {
                    ++locked;
                }
            }
        }

        // Clean up orphan .part files — but never while a generation
        // is running (L17): a job may be writing one right now, and
        // deleting it would fail the job.
        if (!generator_busy) {
            for (auto it = std::filesystem::directory_iterator(cache_dir, ec);
                 !ec && it != std::filesystem::directory_iterator();
                 it.increment(ec)) {
                const std::filesystem::path p = it->path();
                const std::wstring fname = p.filename().wstring();
                const bool is_part_js =
                    fname.size() > 12 &&
                    fname.compare(fname.size() - 12, 12, L".part.mp4.js") == 0;
                if ((p.extension() == L".mp4" && p.stem().extension() == L".part") ||
                    is_part_js) {
                    std::error_code rec;
                    if (std::filesystem::remove(p, rec)) {
                        ++removed;
                    } else if (rec) {
                        ++locked;
                    }
                }
            }
        }
    }
    if (removed > 0) {
        clear_render_caches();
    }

    if (locked > 0) {
        log_warning(&sdk_logger(),
                    format_string("deleted %zu unused cache file(s) (%zu in use by AviUtl2)",
                                  removed, locked));
    } else {
        log_info(&sdk_logger(),
                 format_string("deleted %zu unused cache file(s)", removed));
    }
}

} // namespace hybrid::plugin
