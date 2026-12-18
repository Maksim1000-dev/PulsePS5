#ifndef EMULATOR_SRC_GRAPHICS_PRESENTATION_PERFORMANCEOVERLAYSTATS_H_
#define EMULATOR_SRC_GRAPHICS_PRESENTATION_PERFORMANCEOVERLAYSTATS_H_

#include "common/debugCounters.h"
#include "common/hostStats.h"
#include "graphics/host_gpu/graphicContext.h"
#include "kernel/memory.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace Libs::Graphics::PerformanceStats {

using Clock   = std::chrono::steady_clock;
using Counter = Common::DebugCounters::Counter;

// Telemetry is sampled and aggregated off the draw path; rendering only formats the snapshot.
constexpr size_t FRAME_HISTORY = 120;
constexpr size_t COUNTER_COUNT = static_cast<size_t>(Counter::Count);

using CounterTotals = std::array<uint64_t, COUNTER_COUNT>;

struct Hitch {
	Clock::time_point time {};
	float             ms     = 0.0f;
	CounterTotals     deltas {};
};

// Values shown by the panel, refreshed once per sampling interval.
struct Snapshot {
	double                              fps            = 0.0;
	double                              frame_ms       = 0.0;
	double                              max_frame_ms   = 0.0;
	double                              low_fps        = 0.0; // From the 99th percentile.
	double                              stalled_s      = 0.0;
	uint32_t                            guest_width    = 0;
	uint32_t                            guest_height   = 0;
	std::array<double, COUNTER_COUNT>   rates {};
	std::array<uint64_t, COUNTER_COUNT> totals {};
	CounterTotals                       deltas {};
	uint32_t                            frame_count    = 0;
	size_t                              recent_hitches = 0;
	Hitch                               last_hitch;
	std::string                         hitch_activity;
	uint64_t                            shader_compile_peak_ns  = 0;
	uint64_t                            pipeline_create_peak_ns = 0;
	Common::HostStats                   host;
	std::optional<uint64_t>             device_memory;
	uint64_t                            device_budget = 0;
	std::array<GraphicContext::HeapUsage, VK_MAX_MEMORY_HEAPS> heaps {};
	uint32_t                                                   heap_count = 0;
	std::array<float, FRAME_HISTORY>                           history {};
	size_t                                                     history_count = 0;
	Clock::time_point                                          sample_time {};
	LibKernel::Memory::DebugStats                              guest_memory;
};

void RecordFlip(uint32_t guest_width, uint32_t guest_height) noexcept;
void Toggle() noexcept;
void ToggleDetails() noexcept;

[[nodiscard]] bool     Enabled() noexcept;
[[nodiscard]] bool     DetailsEnabled() noexcept;
[[nodiscard]] uint64_t Revision() noexcept;

// Recomputes rates at most once per refresh interval and returns the latest snapshot.
// Call only on the present thread while the graphics subsystem is alive.
[[nodiscard]] const Snapshot& GetSnapshot(const GraphicContext& graphics);

} // namespace Libs::Graphics::PerformanceStats

#endif // EMULATOR_SRC_GRAPHICS_PRESENTATION_PERFORMANCEOVERLAYSTATS_H_
