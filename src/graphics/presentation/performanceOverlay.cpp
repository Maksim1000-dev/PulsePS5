#include "graphics/presentation/performanceOverlay.h"

#include "common/debugCounters.h"
#include "common/emulatorConfig.h"
#include "common/hostStats.h"
#include "graphics/host_gpu/graphicContext.h"
#include "graphics/presentation/performanceOverlayStats.h"
#include "imgui.h"
#include "kernel/memory.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>

namespace Libs::Graphics {

namespace {

using Counter = PerformanceStats::Counter;
using Stats   = PerformanceStats::Snapshot;
using PerformanceStats::FRAME_HISTORY;

constexpr float FRAME_GRAPH_MS    = 50.0f;
constexpr float FRAME_TIME_GOOD   = 17.5f;
constexpr float FRAME_TIME_MEDIUM = 34.0f;

// Tables as wide as their columns; the default fills the window, which an auto-resizing
// window then never shrinks.
constexpr ImGuiTableFlags TABLE_FLAGS =
    ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoHostExtendX;

constexpr ImU32 GOOD    = IM_COL32(96, 220, 130, 255);
constexpr ImU32 MEDIUM  = IM_COL32(238, 196, 72, 255);
constexpr ImU32 BAD     = IM_COL32(242, 92, 84, 255);
constexpr ImU32 NEUTRAL = IM_COL32(156, 168, 190, 255);

// Glass panel palette shared by the summary cards and the frame graph.
constexpr ImU32 TEXT_PRIMARY  = IM_COL32(240, 246, 255, 255);
constexpr ImU32 TEXT_MUTED    = IM_COL32(152, 170, 200, 255);
constexpr ImU32 TEXT_FAINT    = IM_COL32(106, 124, 156, 255);
constexpr ImU32 SECTION_TEXT  = IM_COL32(182, 214, 255, 255);
constexpr ImU32 ACCENT        = IM_COL32(88, 166, 255, 255);
constexpr ImU32 CARD_BG       = IM_COL32(20, 31, 52, 216);
constexpr ImU32 CARD_BORDER   = IM_COL32(108, 158, 242, 56);
constexpr ImU32 GRAPH_BG      = IM_COL32(8, 13, 24, 190);
constexpr ImU32 TRACK_BG      = IM_COL32(255, 255, 255, 24);
constexpr ImU32 CPU_BAR       = IM_COL32(92, 166, 255, 255);
constexpr ImU32 GPU_BAR       = IM_COL32(150, 130, 255, 255);
constexpr ImU32 RAM_BAR       = IM_COL32(62, 206, 196, 255);

ImU32 FrameTimeColor(double ms) {
	if (ms <= FRAME_TIME_GOOD) {
		return GOOD;
	}
	return ms <= FRAME_TIME_MEDIUM ? MEDIUM : BAD;
}

// Green below `warn`, yellow below `bad`, red above.
ImU32 LevelColor(double value, double warn, double bad) {
	if (value < warn) {
		return GOOD;
	}
	return value < bad ? MEDIUM : BAD;
}

ImVec4 Color(ImU32 color) {
	return ImGui::ColorConvertU32ToFloat4(color);
}

std::string Bytes(uint64_t bytes) {
	constexpr double GIB = 1024.0 * 1024.0 * 1024.0;
	constexpr double MIB = 1024.0 * 1024.0;
	char             buffer[32];
	if (static_cast<double>(bytes) >= GIB) {
		std::snprintf(buffer, sizeof(buffer), "%.2f GB", static_cast<double>(bytes) / GIB);
	} else {
		std::snprintf(buffer, sizeof(buffer), "%.0f MB", static_cast<double>(bytes) / MIB);
	}
	return buffer;
}

std::string Bytes(std::optional<uint64_t> bytes) {
	return bytes ? Bytes(*bytes) : "n/a";
}

std::string Throughput(double bytes_per_second) {
	char buffer[32];
	std::snprintf(buffer, sizeof(buffer), "%.1f MB/s", bytes_per_second / (1024.0 * 1024.0));
	return buffer;
}

std::string Percent(std::optional<double> value) {
	if (!value) {
		return "n/a";
	}
	char buffer[16];
	std::snprintf(buffer, sizeof(buffer), "%.0f%%", *value);
	return buffer;
}

[[gnu::format(printf, 1, 2)]] std::string Fmt(const char* format, ...) {
	char    buffer[128];
	va_list args;
	va_start(args, format);
	std::vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);
	return buffer;
}

void Row(const char* label, const std::string& value, std::optional<ImU32> color = std::nullopt) {
	ImGui::TableNextRow();
	ImGui::TableNextColumn();
	ImGui::PushStyleColor(ImGuiCol_Text, Color(TEXT_MUTED));
	ImGui::TextUnformatted(label);
	ImGui::PopStyleColor();
	ImGui::TableNextColumn();
	if (color) {
		ImGui::TextColored(Color(*color), "%s", value.c_str());
	} else {
		ImGui::PushStyleColor(ImGuiCol_Text, Color(TEXT_PRIMARY));
		ImGui::TextUnformatted(value.c_str());
		ImGui::PopStyleColor();
	}
}

void DrawSectionHeader(const char* title) {
	const ImVec2 origin   = ImGui::GetCursorScreenPos();
	const float  line_h   = ImGui::GetTextLineHeight();
	auto*        draw     = ImGui::GetWindowDrawList();
	draw->AddRectFilled({origin.x, origin.y + 2.0f}, {origin.x + 3.0f, origin.y + line_h - 2.0f},
	                    ACCENT, 1.5f);
	ImGui::Dummy({3.0f, line_h});
	ImGui::SameLine(0.0f, 7.0f);
	ImGui::PushStyleColor(ImGuiCol_Text, Color(SECTION_TEXT));
	ImGui::TextUnformatted(title);
	ImGui::PopStyleColor();
	ImGui::Spacing();
}

bool BeginSection(const char* title) {
	DrawSectionHeader(title);
	return ImGui::BeginTable(title, 2, TABLE_FLAGS);
}

void DrawFrameGraph(const std::array<float, FRAME_HISTORY>& history, size_t count, float width,
                    float height, float scale) {
	const ImVec2 origin = ImGui::GetCursorScreenPos();
	auto*        draw   = ImGui::GetWindowDrawList();
	const float  rounding = 8.0f * scale;
	draw->AddRectFilled(origin, {origin.x + width, origin.y + height}, GRAPH_BG, rounding);

	const float label_room = 24.0f * scale;
	const float chart_right = origin.x + width - label_room;
	const auto  y_of        = [&](float ms) {
		const float fraction = std::clamp(ms, 0.0f, FRAME_GRAPH_MS) / FRAME_GRAPH_MS;
		return origin.y + height - fraction * height;
	};
	const auto label = [&](float ms, const char* text) {
		const float y = y_of(ms);
		draw->AddLine({origin.x, y}, {chart_right, y}, IM_COL32(255, 255, 255, 34), 1.0f);
		draw->AddText(ImGui::GetFont(), 8.5f * scale, {chart_right + 4.0f * scale,
		                                               y - 5.0f * scale},
		              TEXT_FAINT, text);
	};
	label(1000.0f / 60.0f, "60");
	label(1000.0f / 30.0f, "30");
	draw->AddLine({origin.x, origin.y + height - 0.5f}, {chart_right, origin.y + height - 0.5f},
	              IM_COL32(255, 255, 255, 22), 1.0f);

	const float bar = (chart_right - origin.x) / static_cast<float>(FRAME_HISTORY);
	for (size_t i = 0; i < count; i++) {
		const float ms = history[i];
		const float x  = chart_right - static_cast<float>(count - i) * bar;
		const ImU32 color = FrameTimeColor(ms);
		draw->AddRectFilled({x, y_of(ms)}, {x + std::max(bar - 1.0f, 1.0f), origin.y + height - 1.0f},
		                    color, std::min(1.8f * scale, bar * 0.5f));
	}
	if (count == 0) {
		const char*  hint = "collecting frame times";
		const float  size = 9.5f * scale;
		const ImVec2 text_size =
		    ImGui::GetFont()->CalcTextSizeA(size, std::numeric_limits<float>::max(), 0.0f, hint);
		draw->AddText(ImGui::GetFont(), size,
		              {origin.x + (width - text_size.x) * 0.5f,
		               origin.y + (height - text_size.y) * 0.5f},
		              TEXT_FAINT, hint);
	}
	draw->AddRect(origin, {origin.x + width, origin.y + height}, CARD_BORDER, rounding, 0, 1.0f);
	ImGui::Dummy({width, height});
}

struct QuickStat {
	const char* label;
	std::string value;
	double      fraction = 0.0;
	ImU32       color    = ACCENT;
};

void DrawStatStrip(const std::array<QuickStat, 3>& stats, float width, float scale) {
	const float  gap       = 6.0f * scale;
	const float  card_w    = (width - 2.0f * gap) / 3.0f;
	const float  card_h    = 46.0f * scale;
	const float  rounding  = 8.0f * scale;
	const ImVec2 start     = ImGui::GetCursorScreenPos();
	auto*        draw      = ImGui::GetWindowDrawList();
	auto*        font      = ImGui::GetFont();
	for (size_t i = 0; i < stats.size(); i++) {
		const float  x = start.x + static_cast<float>(i) * (card_w + gap);
		const ImVec2 min {x, start.y};
		const ImVec2 max {x + card_w, start.y + card_h};
		draw->AddRectFilled(min, max, CARD_BG, rounding);
		draw->AddRect(min, max, CARD_BORDER, rounding, 0, 1.0f);
		draw->AddText(font, 8.5f * scale, {x + 8.0f * scale, start.y + 6.0f * scale},
		              TEXT_FAINT, stats[i].label);
		draw->AddText(font, 13.5f * scale, {x + 8.0f * scale, start.y + 17.0f * scale},
		              TEXT_PRIMARY, stats[i].value.c_str());
		const float track_y = start.y + card_h - 8.0f * scale;
		const float track_x = x + 8.0f * scale;
		const float track_w = card_w - 16.0f * scale;
		draw->AddRectFilled({track_x, track_y}, {track_x + track_w, track_y + 2.5f * scale},
		                    TRACK_BG, 1.5f * scale);
		const float fill = std::clamp(static_cast<float>(stats[i].fraction), 0.0f, 1.0f);
		if (fill > 0.0f) {
			draw->AddRectFilled({track_x, track_y},
			                    {track_x + std::max(track_w * fill, 2.0f * scale),
			                     track_y + 2.5f * scale},
			                    stats[i].color, 1.5f * scale);
		}
	}
	ImGui::Dummy({width, card_h});
}

void DrawHero(const Stats& shown, float width, float scale) {
	const ImVec2 start    = ImGui::GetCursorScreenPos();
	const float  height   = 74.0f * scale;
	const float  rounding = 10.0f * scale;
	const ImVec2 end {start.x + width, start.y + height};
	auto*        draw = ImGui::GetWindowDrawList();
	auto*        font = ImGui::GetFont();

	draw->AddRectFilled(start, end, CARD_BG, rounding);
	draw->AddRectFilled({start.x + rounding, start.y + 1.0f}, {end.x - rounding, start.y + 2.0f},
	                    IM_COL32(145, 195, 255, 46));
	draw->AddRect(start, end, CARD_BORDER, rounding, 0, 1.0f);
	draw->AddRectFilled({start.x + 1.0f, start.y + 12.0f * scale},
	                    {start.x + 4.0f * scale, end.y - 12.0f * scale}, ACCENT, 2.0f * scale);

	const float pad = 13.0f * scale;
	draw->AddText(font, 8.5f * scale, {start.x + pad + 2.0f * scale, start.y + 8.0f * scale},
	              TEXT_FAINT, "PERFORMANCE");

	std::string chip;
	ImU32       chip_color  = NEUTRAL;
	ImU32       chip_bg     = IM_COL32(255, 255, 255, 16);
	ImU32       chip_border = IM_COL32(255, 255, 255, 38);
	if (shown.stalled_s >= 1.0) {
		chip        = Fmt("STALLED %.0fs", shown.stalled_s);
		chip_color  = BAD;
		chip_bg     = IM_COL32(242, 92, 84, 34);
		chip_border = IM_COL32(242, 92, 84, 110);
	} else if (shown.fps > 0.0) {
		if (shown.recent_hitches > 0) {
			chip        = "HITCHES";
			chip_color  = MEDIUM;
			chip_bg     = IM_COL32(238, 196, 72, 30);
			chip_border = IM_COL32(238, 196, 72, 100);
		} else {
			chip        = "LIVE";
			chip_color  = GOOD;
			chip_bg     = IM_COL32(96, 220, 130, 30);
			chip_border = IM_COL32(96, 220, 130, 100);
		}
	} else {
		chip = "IDLE";
	}
	const float  chip_font = 8.5f * scale;
	const ImVec2 chip_text =
	    font->CalcTextSizeA(chip_font, std::numeric_limits<float>::max(), 0.0f, chip.c_str());
	const float chip_h = 18.0f * scale;
	const float chip_w = chip_text.x + 19.0f * scale;
	const float chip_x = end.x - pad - chip_w;
	const float chip_y = start.y + 8.0f * scale;
	draw->AddRectFilled({chip_x, chip_y}, {chip_x + chip_w, chip_y + chip_h}, chip_bg,
	                    chip_h * 0.5f);
	draw->AddRect({chip_x, chip_y}, {chip_x + chip_w, chip_y + chip_h}, chip_border,
	              chip_h * 0.5f, 0, 1.0f);
	draw->AddCircleFilled({chip_x + 8.0f * scale, chip_y + chip_h * 0.5f}, 2.2f * scale,
	                      chip_color);
	draw->AddText(font, chip_font,
	              {chip_x + 13.0f * scale, chip_y + (chip_h - chip_text.y) * 0.5f}, chip_color,
	              chip.c_str());

	char fps_buffer[32];
	if (shown.fps > 0.0) {
		std::snprintf(fps_buffer, sizeof(fps_buffer), "%.1f", shown.fps);
	} else {
		std::snprintf(fps_buffer, sizeof(fps_buffer), "--");
	}
	const float  fps_size  = 29.0f * scale;
	const ImU32  fps_color = shown.fps > 0.0 ? FrameTimeColor(shown.frame_ms) : TEXT_FAINT;
	const float  fps_x     = start.x + pad + 2.0f * scale;
	const float  fps_y     = start.y + 24.0f * scale;
	const ImVec2 fps_text =
	    font->CalcTextSizeA(fps_size, std::numeric_limits<float>::max(), 0.0f, fps_buffer);
	draw->AddText(font, fps_size, {fps_x, fps_y}, fps_color, fps_buffer);
	draw->AddText(font, 9.5f * scale,
	              {fps_x + fps_text.x + 5.0f * scale, fps_y + fps_text.y - 15.0f * scale},
	              TEXT_MUTED, "FPS");

	char frame_buffer[32];
	if (shown.fps > 0.0) {
		std::snprintf(frame_buffer, sizeof(frame_buffer), "%.1f ms", shown.frame_ms);
	} else {
		std::snprintf(frame_buffer, sizeof(frame_buffer), "-- ms");
	}
	const float  right_x   = end.x - pad;
	const float  frame_font = 15.0f * scale;
	const ImVec2 frame_text =
	    font->CalcTextSizeA(frame_font, std::numeric_limits<float>::max(), 0.0f, frame_buffer);
	draw->AddText(font, frame_font, {right_x - frame_text.x, start.y + 29.0f * scale},
	              TEXT_PRIMARY, frame_buffer);
	const std::string low_text = shown.low_fps > 0.0
	                                 ? Fmt("1%% LOW  %.1f", shown.low_fps)
	                                 : std::string("1% LOW  --");
	const ImVec2 low_size =
	    font->CalcTextSizeA(8.5f * scale, std::numeric_limits<float>::max(), 0.0f, low_text.c_str());
	draw->AddText(font, 8.5f * scale,
	              {right_x - low_size.x, start.y + 50.0f * scale},
	              TEXT_MUTED, low_text.c_str());

	ImGui::Dummy({width, height});
}

const char* PressureName(Common::MemoryPressure pressure) {
	switch (pressure) {
		case Common::MemoryPressure::Normal: return "Normal";
		case Common::MemoryPressure::Warning: return "Warning";
		case Common::MemoryPressure::Critical: return "Critical";
		case Common::MemoryPressure::Unknown: break;
	}
	return "n/a";
}

ImU32 PressureColor(Common::MemoryPressure pressure) {
	switch (pressure) {
		case Common::MemoryPressure::Normal: return GOOD;
		case Common::MemoryPressure::Warning: return MEDIUM;
		case Common::MemoryPressure::Critical: return BAD;
		case Common::MemoryPressure::Unknown: break;
	}
	return NEUTRAL;
}

const char* ThermalName(Common::ThermalPressure thermal) {
	switch (thermal) {
		case Common::ThermalPressure::Nominal: return "Nominal";
		case Common::ThermalPressure::Moderate: return "Moderate";
		case Common::ThermalPressure::Heavy: return "Heavy (throttling)";
		case Common::ThermalPressure::Critical: return "Critical (throttling)";
		case Common::ThermalPressure::Unknown: break;
	}
	return "n/a";
}

ImU32 ThermalColor(Common::ThermalPressure thermal) {
	switch (thermal) {
		case Common::ThermalPressure::Nominal: return GOOD;
		case Common::ThermalPressure::Moderate: return MEDIUM;
		case Common::ThermalPressure::Heavy:
		case Common::ThermalPressure::Critical: return BAD;
		case Common::ThermalPressure::Unknown: break;
	}
	return NEUTRAL;
}

const char* PresentModeName(Config::PresentMode mode) {
	switch (mode) {
		case Config::PresentMode::Fifo: return "FIFO";
		case Config::PresentMode::Mailbox: return "Mailbox";
		case Config::PresentMode::Immediate: return "Immediate";
	}
	return "?";
}

double Rate(const Stats& shown, Counter counter) {
	return shown.rates[static_cast<size_t>(counter)];
}

uint64_t Total(const Stats& shown, Counter counter) {
	return shown.totals[static_cast<size_t>(counter)];
}

void TransferRow(const Stats& shown, const char* label, Counter upload, Counter download) {
	Row(label,
	    Throughput(Rate(shown, upload)) + " up / " + Throughput(Rate(shown, download)) + " down");
}

void GpuActivityRows(const Stats& shown) {
	const auto draws = Rate(shown, Counter::Draws);
	Row("Draw calls", Fmt("%.0f/frame  %.0f/s", draws / std::max(shown.fps, 1.0), draws));
	// Includes present pacing waits, so a high value alone is not a stall.
	Row("CPU waiting on GPU",
	    Fmt("%.0f ms/s  (%.0f waits/s)", Rate(shown, Counter::GpuWaitNs) / 1e6,
	        Rate(shown, Counter::GpuWaits)));
	Row("DCC/CMASK readbacks",
	    Fmt("%.0f ms/s  (%.0f/s)", Rate(shown, Counter::ColorMetadataReadbackNs) / 1e6,
	        Rate(shown, Counter::ColorMetadataReadbacks)));
	Row("DCC/CMASK GPU checks", Fmt("%.0f/s", Rate(shown, Counter::ColorMetadataChecks)));
}

void CompilationRows(const Stats& shown) {
	const auto row = [&](const char* label, Counter count_counter, Counter duration_counter,
	                     uint64_t peak_ns) {
		const auto count = Total(shown, count_counter);
		Row(label,
		    Fmt("%llu  (avg %.1f ms, peak %.1f ms)", static_cast<unsigned long long>(count),
		        count != 0 ? static_cast<double>(Total(shown, duration_counter)) / 1e6 /
		                         static_cast<double>(count)
		                   : 0.0,
		        static_cast<double>(peak_ns) / 1e6),
		    Rate(shown, count_counter) > 0.0 ? MEDIUM : GOOD);
	};
	row("Shader recompiler", Counter::ShadersCompiled, Counter::ShaderCompileNs,
	    shown.shader_compile_peak_ns);
	row("Pipeline compile", Counter::PipelinesCreated, Counter::PipelineCreateNs,
	    shown.pipeline_create_peak_ns);
}

void FrameTimingRows(const Stats& shown) {
	const auto ms = [&](Counter counter) {
		return static_cast<double>(shown.deltas[static_cast<size_t>(counter)]) / 1e6;
	};
	const auto row = [&](const char* label, double first, double second) {
		Row(label, shown.frame_count > 0
		               ? Fmt("%.1f / %.1f", first / shown.frame_count, second / shown.frame_count)
		               : std::string("n/a"));
	};
	row("Guest GPU / compile", ms(Counter::GpuThreadBusyNs),
	    ms(Counter::ShaderCompileNs) + ms(Counter::PipelineCreateNs));
	row("GPU wait / present", ms(Counter::GpuWaitNs), ms(Counter::PresentNs));
	row("Acquire / overlay", ms(Counter::PresentAcquireNs), ms(Counter::OverlayNs));
}

void DrawCompact(const Stats& shown, float width, float scale) {
	const auto& host = shown.host;
	const double cpu_fraction =
	    host.process_cpu_percent ? *host.process_cpu_percent / 100.0 : 0.0;
	const double gpu_fraction = host.gpu_percent ? *host.gpu_percent / 100.0 : 0.0;
	const double ram_fraction =
	    host.process_memory && host.system_memory_total && *host.system_memory_total != 0
	        ? static_cast<double>(*host.process_memory) /
	              static_cast<double>(*host.system_memory_total)
	        : 0.0;
	const std::array<QuickStat, 3> stats {{
	    {"CPU", host.process_cpu_percent ? Fmt("%.0f%%", *host.process_cpu_percent)
	                                     : std::string("n/a"),
	     cpu_fraction, host.process_cpu_percent
	                       ? LevelColor(*host.process_cpu_percent, 75.0, 92.0)
	                       : CPU_BAR},
	    {"GPU", Percent(host.gpu_percent), gpu_fraction,
	     host.gpu_percent ? LevelColor(*host.gpu_percent, 80.0, 95.0) : GPU_BAR},
	    {"RAM", Bytes(host.process_memory), ram_fraction,
	     host.process_memory && host.system_memory_total
	         ? LevelColor(ram_fraction * 100.0, 78.0, 92.0)
	         : RAM_BAR},
	}};
	DrawStatStrip(stats, width, scale);
	ImGui::Spacing();
	DrawSectionHeader("Telemetry");
	if (!ImGui::BeginTable("##compact", 2, TABLE_FLAGS)) {
		return;
	}
	if (shown.max_frame_ms > 0.0) {
		Row("Worst frame", Fmt("%.1f ms", shown.max_frame_ms), FrameTimeColor(shown.max_frame_ms));
	}
	Row("CPU", host.process_cpu_percent
	               ? Fmt("%.0f%%  of %u threads", *host.process_cpu_percent, host.logical_cores)
	               : std::string("n/a"));
	Row("GPU", Percent(host.gpu_percent));
	GpuActivityRows(shown);
	CompilationRows(shown);
	if (shown.device_memory) {
		Row("GPU memory", Bytes(*shown.device_memory) + " / " + Bytes(shown.device_budget));
	}
	TransferRow(shown, "Texture transfers", Counter::TextureUploadBytes,
	            Counter::TextureDownloadBytes);
	TransferRow(shown, "Buffer transfers", Counter::BufferUploadBytes,
	            Counter::BufferDownloadBytes);
	Row("Emulator RAM", Bytes(host.process_memory));
	if (host.system_memory_used && host.system_memory_total) {
		Row("System RAM",
		    Bytes(*host.system_memory_used) + " / " + Bytes(*host.system_memory_total));
	}
	ImGui::EndTable();
}

void DrawFramesAndCpu(const Stats& shown, vk::Extent2D extent) {
	const auto& host = shown.host;
	if (BeginSection("Frames")) {
		if (shown.low_fps > 0.0) {
			Row("1% low", Fmt("%.1f FPS", shown.low_fps), FrameTimeColor(1000.0 / shown.low_fps));
		}
		Row("Worst frame", Fmt("%.1f ms", shown.max_frame_ms), FrameTimeColor(shown.max_frame_ms));
		Row("Hitches (10 s)", Fmt("%zu", shown.recent_hitches),
		    shown.recent_hitches > 0 ? MEDIUM : GOOD);
		if (shown.last_hitch.ms > 0.0f) {
			Row("Last hitch", Fmt("%.0f ms, %.0f s ago", shown.last_hitch.ms,
			                     std::chrono::duration<double>(shown.sample_time -
			                                                   shown.last_hitch.time).count()));
			Row("  Activity", shown.hitch_activity);
		}
		Row("Guest output", shown.guest_width != 0
		                        ? Fmt("%ux%u", shown.guest_width, shown.guest_height)
		                        : std::string("n/a"));
		Row("Window", Fmt("%ux%u  %s  %u Hz", extent.width, extent.height,
		                  PresentModeName(Config::GetPresentMode()), Config::GetVblankFrequency()));
		Row("Flips", Fmt("%.0f/s requested", Rate(shown, Counter::FlipsRequested)));
		const auto rejected = Rate(shown, Counter::FlipsRejected);
		Row("Flip queue full", Fmt("%.0f/s", rejected), rejected > 0.0 ? BAD : GOOD);
		const auto late = Rate(shown, Counter::LateVblanks);
		Row("Late vblanks", Fmt("%.0f/s", late), LevelColor(late, 1.0, 10.0));
		Row("Swapchain rebuilds",
		    Fmt("%llu  (dropped %llu)",
		        static_cast<unsigned long long>(Total(shown, Counter::SwapchainRecreations)),
		        static_cast<unsigned long long>(Total(shown, Counter::DroppedPresents))));
		ImGui::EndTable();
	}
	if (BeginSection("CPU")) {
		Row("Emulator",
		    host.process_cpu_percent
		        ? Fmt("%.0f%% of %u threads  (%.1f cores)", *host.process_cpu_percent,
		              host.logical_cores, *host.process_cpu_percent * host.logical_cores / 100.0)
		        : std::string("n/a"));
		Row("Machine", Percent(host.system_cpu_percent),
		    host.system_cpu_percent ? std::optional(LevelColor(*host.system_cpu_percent, 70, 90))
		                            : std::nullopt);
		if (host.thread_count) {
			Row("Host threads", Fmt("%u", *host.thread_count));
		}
		for (const auto& thread: host.busiest_threads) {
			Row(Fmt("  %.24s", thread.name.c_str()).c_str(),
			    shown.frame_count > 0 && shown.fps > 0.0
			        ? Fmt("%.0f%%  ~%.1f ms/frame", thread.cpu_percent,
			              thread.cpu_percent * 10.0 / shown.fps)
			        : Fmt("%.0f%%  n/a ms/frame", thread.cpu_percent),
			    LevelColor(thread.cpu_percent, 70, 95));
		}
		if (host.context_switches_per_s) {
			Row("Context switches", Fmt("%.0f/s", *host.context_switches_per_s));
		}
		if (host.page_faults_per_s) {
			Row("Page faults", Fmt("%.0f/s  (%.0f from disk)", *host.page_faults_per_s,
			                       host.page_ins_per_s.value_or(0.0)));
		}
		Row("Thermal", ThermalName(host.thermal_pressure), ThermalColor(host.thermal_pressure));
		const auto emulated = Rate(shown, Counter::EmulatedInstructions);
		Row("Emulated instrs", Fmt("%.0f/s", emulated), LevelColor(emulated, 1000, 100000));
		const auto unresolved = Rate(shown, Counter::UnresolvedImportCalls);
		Row("Missing HLE calls",
		    Fmt("%.0f/s  (%llu total)", unresolved,
		        static_cast<unsigned long long>(Total(shown, Counter::UnresolvedImportCalls))),
		    unresolved > 0.0 ? MEDIUM : GOOD);
		ImGui::EndTable();
	}
}

std::string GpuName(const Common::HostStats& host, const GraphicContext& graphics) {
	if (host.gpu_model.empty()) {
		return graphics.GetPhysicalDeviceProperties().deviceName.data();
	}
	return host.gpu_cores ? Fmt("%s (%u cores)", host.gpu_model.c_str(), *host.gpu_cores)
	                      : host.gpu_model;
}

void DrawGpu(const Stats& shown, const GraphicContext& graphics) {
	const auto& host = shown.host;
	if (BeginSection("GPU")) {
		Row("Device", GpuName(host, graphics));
		Row("Utilization", Percent(host.gpu_percent),
		    host.gpu_percent ? std::optional(LevelColor(*host.gpu_percent, 80, 95)) : std::nullopt);
		if (host.gpu_renderer_percent || host.gpu_tiler_percent) {
			Row("Renderer / tiler",
			    Percent(host.gpu_renderer_percent) + " / " + Percent(host.gpu_tiler_percent));
		}
		if (host.gpu_memory_in_use) {
			Row("Driver memory", Bytes(*host.gpu_memory_in_use) + " in use / " +
			                         Bytes(host.gpu_memory_allocated) + " allocated");
		}
		if (host.gpu_recoveries) {
			Row("GPU resets", Fmt("%llu", static_cast<unsigned long long>(*host.gpu_recoveries)),
			    *host.gpu_recoveries > 0 ? BAD : GOOD);
		}
		const double fps = std::max(shown.fps, 1.0);
		GpuActivityRows(shown);
		Row("Instances", Fmt("%.0f/frame", Rate(shown, Counter::DrawInstances) / fps));
		Row("Indirect draws", Fmt("%.0f/s", Rate(shown, Counter::IndirectDraws)));
		Row("Dispatches", Fmt("%.0f/frame  %.0f/s", Rate(shown, Counter::Dispatches) / fps,
		                      Rate(shown, Counter::Dispatches)));
		Row("Queue submits", Fmt("%.0f/s", Rate(shown, Counter::QueueSubmits)));
		const auto faults = Rate(shown, Counter::GpuFaults);
		Row("Write-tracking faults", Fmt("%.0f/s", faults), LevelColor(faults, 20000, 100000));
		CompilationRows(shown);
		ImGui::EndTable();
	}
	if (BeginSection("Frame activity (ms/frame)")) {
		FrameTimingRows(shown);
		ImGui::EndTable();
	}
	ImGui::PushStyleColor(ImGuiCol_Text, Color(TEXT_FAINT));
	ImGui::TextUnformatted("Host time; scopes overlap");
	ImGui::PopStyleColor();
	if (BeginSection("GPU memory")) {
		if (shown.device_memory) {
			const double share = shown.device_budget != 0
			                         ? static_cast<double>(*shown.device_memory) /
			                               static_cast<double>(shown.device_budget) * 100.0
			                         : 0.0;
			Row("Vulkan budget", Bytes(*shown.device_memory) + " / " + Bytes(shown.device_budget),
			    LevelColor(share, 80, 95));
		}
		for (size_t heap = 0; heap < shown.heap_count; heap++) {
			const auto& usage = shown.heaps[heap];
			Row(Fmt("  Heap %zu%s", heap, usage.device_local ? " (device)" : "").c_str(),
			    Bytes(usage.usage) + " / " + Bytes(usage.budget) +
			        Fmt("  %u allocs", usage.allocations));
		}
		TransferRow(shown, "Texture transfers", Counter::TextureUploadBytes,
		            Counter::TextureDownloadBytes);
		Row("Texture evictions", Fmt("%.0f/s", Rate(shown, Counter::TextureEvictions)));
		TransferRow(shown, "Buffer transfers", Counter::BufferUploadBytes,
		            Counter::BufferDownloadBytes);
		Row("Buffer evictions", Fmt("%.0f/s", Rate(shown, Counter::BufferEvictions)));
		ImGui::EndTable();
	}
}

void DrawMemoryAndIo(const Stats& shown) {
	const auto& host  = shown.host;
	const auto& guest = shown.guest_memory;
	if (BeginSection("PS5 memory")) {
		const auto direct_used = guest.direct_allocated + guest.pooled_allocated;
		Row("Direct", Bytes(direct_used) + " / " + Bytes(guest.direct_total),
		    LevelColor(guest.direct_total != 0 ? static_cast<double>(direct_used) /
		                                             static_cast<double>(guest.direct_total) * 100.0
		                                       : 0.0,
		               85, 97));
		Row("  Mapped", Bytes(guest.direct_mapped));
		Row("  Pool",
		    Bytes(guest.pooled_allocated) + " (" + Bytes(guest.pool_committed) + " committed)");
		Row("Flexible", Bytes(guest.flexible_used) + " / " + Bytes(guest.flexible_total));
		Row("Extended", Bytes(guest.automatic_allocated));
		// Past its total a side sees no page-table entries available.
		const auto percent = std::max(guest.cpu_page_entries * 100 / guest.cpu_page_entries_total,
		                              guest.gpu_page_entries * 100 / guest.gpu_page_entries_total);
		Row("Page table (2 MB)",
		    Fmt("CPU %llu / %llu  GPU %llu / %llu",
		        static_cast<unsigned long long>(guest.cpu_page_entries),
		        static_cast<unsigned long long>(guest.cpu_page_entries_total),
		        static_cast<unsigned long long>(guest.gpu_page_entries),
		        static_cast<unsigned long long>(guest.gpu_page_entries_total)),
		    LevelColor(static_cast<double>(percent), 90, 100));
		ImGui::EndTable();
	}
	if (BeginSection("Emulator process")) {
		Row("Footprint", Bytes(host.process_memory));
		Row("Resident", Bytes(host.process_resident));
		if (host.process_compressed) {
			Row("Compressed / swapped", Bytes(*host.process_compressed),
			    *host.process_compressed > (1ull << 30u) ? MEDIUM : GOOD);
		}
		Row("File-backed", Bytes(host.process_file_backed));
		Row("Address space", Bytes(host.process_virtual));
		ImGui::EndTable();
	}
	if (BeginSection("System memory")) {
		if (host.system_memory_used && host.system_memory_total) {
			Row("Used", Bytes(*host.system_memory_used) + " / " + Bytes(*host.system_memory_total));
		}
		if (host.system_wired) {
			Row("Wired", Bytes(*host.system_wired));
		}
		if (host.system_compressed) {
			Row("Compressed", Bytes(*host.system_compressed));
		}
		Row("Cached files", Bytes(host.system_cached));
		Row("Free", Bytes(host.system_free));
		if (host.swap_used) {
			Row("Swap", Bytes(*host.swap_used) + " / " + Bytes(host.swap_total),
			    *host.swap_used > (4ull << 30u) ? MEDIUM : GOOD);
		}
		Row("Pressure", PressureName(host.memory_pressure), PressureColor(host.memory_pressure));
		ImGui::EndTable();
	}
	if (BeginSection("I/O & audio")) {
		Row("Disk read / write", Throughput(host.disk_read_per_s.value_or(0.0)) + " / " +
		                             Throughput(host.disk_write_per_s.value_or(0.0)));
		Row("Guest file read / write", Throughput(Rate(shown, Counter::GuestFileReadBytes)) +
		                                   " / " +
		                                   Throughput(Rate(shown, Counter::GuestFileWriteBytes)));
		const auto underruns = Rate(shown, Counter::AudioUnderruns);
		Row("Audio underruns",
		    Fmt("%.0f/s  (%llu total)", underruns,
		        static_cast<unsigned long long>(Total(shown, Counter::AudioUnderruns))),
		    underruns > 0.0 ? BAD : GOOD);
		ImGui::EndTable();
	}
}

} // namespace

void PerformanceOverlayRecordFlip(uint32_t guest_width, uint32_t guest_height) noexcept {
	PerformanceStats::RecordFlip(guest_width, guest_height);
}

bool PerformanceOverlayEnabled() noexcept {
	return PerformanceStats::Enabled();
}

void TogglePerformanceOverlay() noexcept {
	PerformanceStats::Toggle();
}

void TogglePerformanceOverlayDetails() noexcept {
	PerformanceStats::ToggleDetails();
}

uint64_t PerformanceOverlayRevision() noexcept {
	return PerformanceStats::Revision();
}

float DrawPerformanceOverlay(const GraphicContext& graphics, vk::Extent2D extent) {
	if (!PerformanceOverlayEnabled()) {
		return 0.0f;
	}
	const auto& shown   = PerformanceStats::GetSnapshot(graphics);
	const bool  details = PerformanceStats::DetailsEnabled();

	const float scale = std::clamp(std::min(static_cast<float>(extent.width) / 1920.0f,
	                                        static_cast<float>(extent.height) / 1080.0f),
	                               0.75f, 1.5f);
	const float content_width = (details ? 344.0f : 276.0f) * scale;
	ImGui::SetNextWindowPos({static_cast<float>(extent.width) - 12.0f * scale, 12.0f * scale},
	                        ImGuiCond_Always, {1.0f, 0.0f});
	constexpr ImGuiWindowFlags FLAGS =
	    ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
	    ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
	    ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoBringToFrontOnFocus |
	    ImGuiWindowFlags_AlwaysAutoResize;
	ImGui::PushFont(nullptr, (details ? 13.0f : 14.0f) * scale);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 14.0f * scale);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.0f);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {12.0f * scale, 10.0f * scale});
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, {8.0f * scale, 5.0f * scale});
	ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, {4.0f * scale, 2.0f * scale});
	ImGui::PushStyleColor(ImGuiCol_WindowBg, Color(IM_COL32(12, 18, 31, 234)));
	ImGui::PushStyleColor(ImGuiCol_Border, Color(IM_COL32(110, 160, 242, 72)));
	ImGui::PushStyleColor(ImGuiCol_Text, Color(TEXT_PRIMARY));
	ImGui::PushStyleColor(ImGuiCol_TextDisabled, Color(TEXT_MUTED));
	ImGui::PushStyleColor(ImGuiCol_Separator, Color(CARD_BORDER));
	ImGui::PushStyleColor(ImGuiCol_TableBorderLight, Color(IM_COL32(255, 255, 255, 12)));
	float bottom = 0.0f;
	if (ImGui::Begin("##kyty_performance_overlay", nullptr, FLAGS)) {
		DrawHero(shown, content_width, scale);
		DrawSectionHeader("Frame time");
		DrawFrameGraph(shown.history, shown.history_count, content_width,
		               (details ? 68.0f : 54.0f) * scale, scale);
		if (details) {
			// Three columns keep the detailed panel within a 720p window.
			if (ImGui::BeginTable("##details", 3, TABLE_FLAGS)) {
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				DrawFramesAndCpu(shown, extent);
				ImGui::TableNextColumn();
				DrawGpu(shown, graphics);
				ImGui::TableNextColumn();
				DrawMemoryAndIo(shown);
				ImGui::EndTable();
			}
		} else {
			ImGui::Spacing();
			DrawCompact(shown, content_width, scale);
		}
		ImGui::Spacing();
		ImGui::PushStyleColor(ImGuiCol_Text, Color(TEXT_FAINT));
#if defined(__APPLE__)
		ImGui::TextUnformatted(details ? "Cmd+Shift+P  Compact     Cmd+P  Hide"
		                               : "Cmd+Shift+P  Details     Cmd+P  Hide");
#else
		ImGui::TextUnformatted(details ? "Shift+F2  Compact     F2  Hide"
		                               : "Shift+F2  Details     F2  Hide");
#endif
		ImGui::PopStyleColor();
		bottom = ImGui::GetWindowPos().y + ImGui::GetWindowSize().y;
	}
	ImGui::End();
	ImGui::PopStyleColor(6);
	ImGui::PopStyleVar(5);
	ImGui::PopFont();
	return bottom;
}

} // namespace Libs::Graphics
