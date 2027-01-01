// mp4_exporter.cpp — see mp4_exporter.hpp.

#include "mp4_exporter.hpp"

#include <algorithm>

#include "process.hpp"

namespace hybrid {

std::vector<std::string> build_ffmpeg_args(const std::filesystem::path& input,
                                           const std::filesystem::path& output,
                                           const std::string& ffmpeg_preset,
                                           int crf) {
    return {
        "-y",
        "-i", path_to_utf8(input),
        "-an",
        "-c:v", "libx264",
        "-preset", ffmpeg_preset,
        "-crf", std::to_string(crf),
        path_to_utf8(output),
    };
}

bool export_mp4(const std::filesystem::path& input,
                const std::filesystem::path& output_part,
                const Settings& settings,
                const std::filesystem::path& ffmpeg_exe,
                ILogger* logger,
                std::string& error_out) {
    if (ffmpeg_exe.has_parent_path()) {
        std::error_code ec;
        if (!std::filesystem::is_regular_file(ffmpeg_exe, ec)) {
            error_out = "ffmpeg not found: " + path_to_utf8(ffmpeg_exe);
            return false;
        }
    }
    const std::vector<std::string> args = build_ffmpeg_args(
        input, output_part, settings.ffmpeg_preset, settings.crf);
    // Bound the run (M9): 120 s base plus 2 s per frame, capped at 1 h.
    // Clamp frames before multiplying to avoid signed overflow.
    const std::int64_t frames =
        std::clamp<std::int64_t>(settings.interval.frame_count(), 0, 1800);
    const int timeout_ms = static_cast<int>(
        std::min<std::int64_t>(3600000, 120000 + 2000 * frames));
    const ProcessResult proc = run_capture(ffmpeg_exe, args, std::nullopt, timeout_ms);
    if (!proc.started) {
        error_out = "could not start ffmpeg: " + proc.error;
        return false;
    }
    if (proc.timed_out) {
        error_out = "ffmpeg timed out";
        return false;
    }
    if (proc.exit_code != 0) {
        error_out = "ffmpeg exited with code " + std::to_string(proc.exit_code) +
                    ": " + proc.stderr_text;
        return false;
    }
    log_info(logger, "exported mp4: " + path_to_utf8(output_part));
    return true;
}

} // namespace hybrid
