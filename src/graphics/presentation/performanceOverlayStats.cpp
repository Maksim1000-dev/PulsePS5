#include "performanceOverlayStats.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>

namespace Libs::Graphics::PerformanceStats {

namespace {

constexpr auto REFRESH_INTERVAL = std::chrono::seconds(1);
constexpr auto HITCH_WINDOW     = std::chrono::seconds(10);
// At least 50 ms per hitch means at most 200 can finish in a ten-second window.
constexpr size_t HITCH_HISTORY = 256;

struct FrameWindow {
	std::array<float, FRAME_HISTORY> intervals_ms {};
	size_t                           next         = 0;
	size_t                           count        = 0;
	uint32_t                         flips        = 0;
	float                            max_ms       = 0.0f;
	uint32_t                         guest_width  = 0;
	uint32_t                         guest_height = 0;
	Clock::time_point                last_flip    = {};
	Clock::time_point                window_start = {};
	CounterTotals                    flip_totals {};
	float                            average_ms = 0.0f;
	std::array<Hitch, HITCH_HISTORY> hitches {};
	size_t                           next_hitch = 0;

	void Record(Clock::time_point now, const CounterTotals& totals) {
		if (window_start == Clock::time_point {}) {
			window_start = now;
		}
		if (last_flip != Clock::time_point {}) {
			const float ms     = std::chrono::duration<float, std::milli>(now - last_flip).count();
			intervals_ms[next] = ms;
			next               = (next + 1) % FRAME_HISTORY;
			count              = std::min(count + 1, FRAME_HISTORY);
			max_ms             = std::max(max_ms, ms);
			if (average_ms > 0.0f && ms > 50.0f && ms >= 2.0f * average_ms) {
				auto& hitch = hitches[next_hitch];
				hitch.time  = now;
				hitch.ms    = ms;
				// Timers publish on completion; concurrent/nested work can overlap frames.
				for (size_t i = 0; i < totals.size(); i++) {
					hitch.deltas[i] = totals[i] - flip_totals[i];
				}
				next_hitch = (next_hitch + 1) % HITCH_HISTORY;
			}
			average_ms = average_ms > 0.0f ? average_ms * 0.95f + ms * 0.05f : ms;
		}
		flip_totals = totals;
		last_flip   = now;
		flips++;
	}

	[[nodiscard]] size_t RecentHitches(Clock::time_point now) const {
		return std::count_if(hitches.begin(), hitches.end(), [now](const Hitch& hitch) {
			return hitch.ms > 0.0f && hitch.time <= now && now - hitch.time < HITCH_WINDOW;
		});
	}
};

CounterTotals ReadCounters() {
	CounterTotals totals {};
	for (size_t i = 0; i < totals.size(); i++) {
		totals[i] = Common::DebugCounters::Get(static_cast<Counter>(i));
	}
	return totals;
}

std::mutex            g_frame_mutex;
FrameWindow           g_frames;
std::atomic<uint64_t> g_generation {0};
std::atomic<bool>     g_details {false};
std::atomic<uint64_t> g_revision {0};

std::mutex                  g_host_mutex;
Common::HostStats           g_host_stats;
uint64_t                    g_host_generation = 0;
std::condition_variable_any g_sampler_wait;
std::jthread                g_sampler;

void SetEnabled(bool enabled) {
	{
		std::scoped_lock lock(g_host_mutex);
		if (enabled) {
			std::scoped_lock frame_lock(g_frame_mutex);
			g_frames = {};
			g_generation.fetch_add(1, std::memory_order_release);
		}
		Common::DebugCounters::SetEnabled(enabled);
	}
	g_sampler_wait.notify_all();
}

bool GuestStalled(Clock::time_point now) {
	std::scoped_lock lock(g_frame_mutex);
	return now - g_frames.last_flip >= REFRESH_INTERVAL;
}

// Host statistics can block for milliseconds (IOKit, thread enumeration), so sample them off
// the present path. While the guest stops flipping (loading screens), ask for one repaint per
// interval.
void SamplerThread(const std::stop_token& stop) {
	std::optional<Common::HostStatsSampler> sampler;
	uint64_t                                sampled_generation = 0;
	std::unique_lock                        lock(g_host_mutex);
	while (!stop.stop_requested()) {
		g_sampler_wait.wait(lock, stop, [] { return Common::DebugCounters::Enabled(); });
		if (stop.stop_requested()) {
			break;
		}
		const auto generation = g_generation.load(std::memory_order_acquire);
		lock.unlock();
		if (!sampler || generation != sampled_generation) {
			sampler.emplace();
			sampled_generation = generation;
		}
		auto stats = sampler->Sample();
		lock.lock();
		g_host_stats      = std::move(stats);
		g_host_generation = generation;
		if (Common::DebugCounters::Enabled() && GuestStalled(Clock::now())) {
			g_revision.fetch_add(1, std::memory_order_acq_rel);
		}
		g_sampler_wait.wait_for(lock, stop, REFRESH_INTERVAL, [generation] {
			return !Common::DebugCounters::Enabled() ||
			       generation != g_generation.load(std::memory_order_acquire);
		});
	}
}

void EnsureSampler() {
	static std::once_flag once;
	std::call_once(once, [] { g_sampler = std::jthread(SamplerThread); });
}

[[gnu::format(printf, 1, 2)]] std::string FormatText(const char* format, ...) {
	char    buffer[128];
	va_list args;
	va_start(args, format);
	std::vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);
	return buffer;
}

std::string FormatHitchActivity(const Hitch& hitch) {
	const auto delta = [&](Counter counter) {
		return static_cast<double>(hitch.deltas[static_cast<size_t>(counter)]);
	};
	const auto ms = [&](Counter counter) { return delta(counter) / 1e6; };
	struct Activity {
		const char* name;
		double      ms;
	};
	std::array activity {
	    Activity {"compile", ms(Counter::ShaderCompileNs) + ms(Counter::PipelineCreateNs)},
	    Activity {"GPU wait", ms(Counter::GpuWaitNs)},
	    Activity {"readback", ms(Counter::ColorMetadataReadbackNs)},
	    Activity {"acquire", ms(Counter::PresentAcquireNs)},
	    Activity {"overlay", ms(Counter::OverlayNs)},
	    Activity {"other present",
	              std::max(0.0, ms(Counter::PresentNs) - ms(Counter::PresentAcquireNs) -
	                                ms(Counter::OverlayNs))}};
	std::partial_sort(activity.begin(), activity.begin() + 2, activity.end(),
	                  [](const Activity& a, const Activity& b) { return a.ms > b.ms; });
	std::string text;
	size_t      count = 0;
	const auto  add   = [&](bool include, const std::string& hint) {
		if (include && count < 2) {
			text += (count++ == 0 ? "" : ", ") + hint;
		}
	};
	for (size_t i = 0; i < 2; i++) {
		add(activity[i].ms >= std::max(1.0, hitch.ms * 0.1),
		    FormatText("%s %.0f ms", activity[i].name, activity[i].ms));
	}
	const double uploads =
	    (delta(Counter::TextureUploadBytes) + delta(Counter::BufferUploadBytes)) /
	    (1024.0 * 1024.0);
	const double reads = delta(Counter::GuestFileReadBytes) / (1024.0 * 1024.0);
	add(delta(Counter::SwapchainRecreations) > 0, "swapchain rebuild");
	add(uploads >= 8.0, FormatText("uploads %.0f MB", uploads));
	add(reads >= 1.0, FormatText("file reads %.0f MB", reads));
	if (text.empty()) {
		add(ms(Counter::GpuThreadBusyNs) >= std::max(1.0, hitch.ms * 0.1),
		    FormatText("guest GPU %.0f ms", ms(Counter::GpuThreadBusyNs)));
	}
	return text.empty() ? "no clear activity" : text;
}

void Refresh(Snapshot& shown, const GraphicContext& graphics, Clock::time_point now,
             uint64_t generation) {
	const double seconds = shown.sample_time == Clock::time_point {}
	                           ? 0.0
	                           : std::chrono::duration<double>(now - shown.sample_time).count();
	for (size_t i = 0; i < COUNTER_COUNT; i++) {
		const auto value = Common::DebugCounters::Get(static_cast<Counter>(i));
		shown.deltas[i]  = seconds > 0.0 ? value - shown.totals[i] : 0;
		shown.rates[i]   = seconds > 0.0 ? static_cast<double>(shown.deltas[i]) / seconds : 0.0;
		shown.totals[i]  = value;
	}
	if (seconds <= 0.0) {
		shown.frame_count = 0;
	}
	shown.shader_compile_peak_ns  = Common::DebugCounters::Get(Common::DebugCounters::Peak::ShaderCompileNs);
	shown.pipeline_create_peak_ns = Common::DebugCounters::Get(Common::DebugCounters::Peak::PipelineCreateNs);
	shown.sample_time             = now;
	{
		std::scoped_lock lock(g_host_mutex);
		if (g_host_generation == generation) {
			shown.host = g_host_stats;
		}
	}
	shown.heap_count = graphics.GetHeapUsage(shown.heaps);
	shown.device_memory =
	    graphics.CanReportMemoryUsage() ? std::optional<uint64_t>(0) : std::nullopt;
	shown.device_budget = 0;
	const bool discrete =
	    graphics.GetPhysicalDeviceProperties().deviceType == vk::PhysicalDeviceType::eDiscreteGpu;
	for (uint32_t i = 0; i < shown.heap_count; i++) {
		const auto& heap = shown.heaps[i];
		if (shown.device_memory && (!discrete || heap.device_local)) {
			*shown.device_memory += heap.usage;
			shown.device_budget += heap.budget;
		}
	}
	if (g_details.load(std::memory_order_acquire)) {
		shown.guest_memory = LibKernel::Memory::GetDebugStats();
	}
}

} // namespace

void RecordFlip(uint32_t guest_width, uint32_t guest_height) noexcept {
	if (!Common::DebugCounters::Enabled()) {
		return;
	}
	std::scoped_lock lock(g_frame_mutex);
	g_frames.Record(Clock::now(), ReadCounters());
	g_frames.guest_width  = guest_width;
	g_frames.guest_height = guest_height;
}

void Toggle() noexcept {
	SetEnabled(!Common::DebugCounters::Enabled());
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

void ToggleDetails() noexcept {
	if (Common::DebugCounters::Enabled()) {
		g_details.store(!g_details.load(std::memory_order_acquire), std::memory_order_release);
	} else {
		g_details.store(true, std::memory_order_release);
		SetEnabled(true);
	}
	g_revision.fetch_add(1, std::memory_order_acq_rel);
}

bool Enabled() noexcept {
	return Common::DebugCounters::Enabled();
}

bool DetailsEnabled() noexcept {
	return g_details.load(std::memory_order_acquire);
}

uint64_t Revision() noexcept {
	return g_revision.load(std::memory_order_acquire);
}

const Snapshot& GetSnapshot(const GraphicContext& graphics) {
	EnsureSampler();

	static Snapshot shown;
	static uint64_t shown_generation = 0;
	static bool     shown_details    = false;
	const auto      generation       = g_generation.load(std::memory_order_acquire);
	const bool      details          = g_details.load(std::memory_order_acquire);
	const auto      now              = Clock::now();
	if (generation != shown_generation) {
		shown            = {};
		shown_generation = generation;
	}
	if (shown.sample_time == Clock::time_point {} || now - shown.sample_time >= REFRESH_INTERVAL ||
	    details != shown_details) {
		{
			std::scoped_lock lock(g_frame_mutex);
			auto&            frames = g_frames;
			shown.history_count     = frames.count;
			for (size_t i = 0; i < frames.count; i++) {
				shown.history[i] =
				    frames.intervals_ms[(frames.next + FRAME_HISTORY - frames.count + i) %
				                        FRAME_HISTORY];
			}
			if (frames.window_start == Clock::time_point {}) {
				frames.window_start = now;
			}
			const double seconds = std::chrono::duration<double>(now - frames.window_start).count();
			shown.fps            = seconds > 0.0 ? frames.flips / seconds : 0.0;
			shown.frame_ms       = frames.flips > 0 ? seconds * 1000.0 / frames.flips : 0.0;
			shown.max_frame_ms   = frames.max_ms;
			shown.frame_count    = frames.flips;
			shown.recent_hitches = frames.RecentHitches(now);
			shown.last_hitch = frames.hitches[(frames.next_hitch + HITCH_HISTORY - 1) % HITCH_HISTORY];
			shown.stalled_s  = frames.last_flip == Clock::time_point {}
			                       ? 0.0
			                       : std::chrono::duration<double>(now - frames.last_flip).count();
			shown.guest_width  = frames.guest_width;
			shown.guest_height = frames.guest_height;
			frames.flips        = 0;
			frames.max_ms       = 0.0f;
			frames.window_start = now;
		}
		shown.hitch_activity = FormatHitchActivity(shown.last_hitch);
		shown_details        = details;
		Refresh(shown, graphics, now, generation);
		if (shown.history_count > 0) {
			auto       sorted     = shown.history;
			const auto end        = sorted.begin() + shown.history_count;
			const auto percentile = sorted.begin() + shown.history_count * 99 / 100;
			std::nth_element(sorted.begin(), percentile, end);
			shown.low_fps = *percentile > 0.0f ? 1000.0 / *percentile : 0.0;
		}
	}
	return shown;
}

} // namespace Libs::Graphics::PerformanceStats
