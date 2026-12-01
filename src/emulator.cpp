#include "emulator.h"

#include "common/abi.h"
#include "common/assert.h"
#include "common/emulatorConfig.h"
#include "common/file.h"
#include "common/logging/log.h"
#include "common/profiler.h"
#include "common/singleton.h"
#include "common/stringUtils.h"
#include "common/subsystems.h"
#include "common/systemInfo.h"
#include "common/threads.h"
#include "common/zip.h"
#include "graphics/presentation/systemOverlay.h"
#include "graphics/presentation/window.h"
#include "kernel/fileSystem.h"
#include "kernel/memory.h"
#include "kernel/pthread.h"
#include "kytyGitVersion.h"
#include "libs/agc.h"
#include "libs/audio.h"
#include "libs/controller.h"
#include "libs/libs.h"
#include "libs/network.h"
#include "loader/additionalContent.h"
#include "loader/runtimeLinker.h"
#include "loader/systemContent.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <string_view>
#include <thread>

namespace Emulator {

static void PrintSystemInfo() {
	const Common::SystemInfo info = Common::GetSystemInfo();

#if defined(__APPLE__)
	static constexpr auto platform_name = "macOS";
#elif KYTY_PLATFORM == KYTY_PLATFORM_WINDOWS
	static constexpr auto platform_name = "Windows";
#elif KYTY_PLATFORM == KYTY_PLATFORM_LINUX
	static constexpr auto platform_name = "Linux";
#else
	static constexpr auto platform_name = "Unknown";
#endif

	LOGF("Build\n"
	     "  version: %s\n\n"
	     "Host\n"
	     "  os:      %s\n"
	     "  cpu:     %s\n"
	     "  threads: %u\n\n",
	     KYTY_BUILD_LABEL, platform_name, info.ProcessorName.c_str(),
	     std::thread::hardware_concurrency());
}

static void KytyClose() {
	auto* rt = Common::Singleton<Loader::RuntimeLinker>::Instance();

	rt->Clear();

	LOGF("done!\n");

	Common::Subsystems::EmergencyShutdownActive();
}

static void MountOrCreateDir(const std::filesystem::path& dir, const std::string& point) {
	if (!Common::File::IsDirectoryExisting(dir)) {
		Common::File::CreateDirectories(dir);
	}

	EXIT_NOT_IMPLEMENTED(!Common::File::IsDirectoryExisting(dir));

	Libs::LibKernel::FileSystem::Mount(dir, point);
	auto dir_text = Common::PathToString(dir);
	LOGF("Mounted %s -> %s\n", point.c_str(), dir_text.c_str());
}

static void MountSandboxDirs() {
	std::string title_id;
	if (!Loader::SystemContentParamSfoGetString("TITLE_ID", &title_id) || title_id.empty()) {
		title_id = "UNKNOWN";
	}

	MountOrCreateDir("_DownloadData/" + title_id, "/download0");
	MountOrCreateDir("_TempData/" + title_id, "/temp0");
	MountOrCreateDir("_TempData/" + title_id, "/temp");
}

static void Init(const Config::ConfigOptions& cfg, const std::filesystem::path& param_json,
                 Common::Subsystems& subsystems) {
	EXIT_IF(!Common::Thread::IsMainThread());

	subsystems.Initialize<Config::Lifecycle>();
	Config::Load(cfg);
	subsystems.Initialize<Log::Lifecycle>();

	if (Common::File::IsFileExisting(param_json)) {
		Loader::SystemContentLoadParamSfo(param_json);
	}
	if (cfg.splash_enabled) {
		Libs::Graphics::InitializeSplashScreen(param_json.parent_path());
	}

	// Initialization order is explicit; destruction is automatic and reversed.
	// Memory reserves only the fixed system region here. The remaining guest regions are
	// reserved from Agc::Initialize() after the Vulkan device exists, so host drivers such as
	// NVIDIA NGX (DLSS) and ray tracing can allocate their own virtual address space first.
	subsystems.Initialize<Libs::LibKernel::PthreadLifecycle>();
	subsystems.Initialize<Profiler::Lifecycle>();
	subsystems.Initialize<Libs::Network::Lifecycle>();
	subsystems.Initialize<Libs::LibKernel::Memory::Lifecycle>();
	subsystems.Initialize<Libs::LibKernel::FileSystem::Lifecycle>();
	subsystems.Initialize<Libs::Controller::Lifecycle>();
	subsystems.Initialize<Libs::Audio::Lifecycle>();
	subsystems.Initialize<Libs::Graphics::Lifecycle>();
}

static void LoadElf(const std::filesystem::path& elf, bool dbg_print_reloc = false,
                    const std::filesystem::path& save_name = {}) {
	auto* rt = Common::Singleton<Loader::RuntimeLinker>::Instance();

	auto* program = rt->LoadProgram(
	    Libs::LibKernel::FileSystem::GetRealFilename(Common::PathToGenericString(elf)));

	if (dbg_print_reloc) {
		program->dbg_print_reloc = true;
	}

	if (!save_name.empty()) {
		rt->SaveProgram(program, Libs::LibKernel::FileSystem::GetRealFilename(
		                             Common::PathToGenericString(save_name)));
	}
}

static uint64_t OverlayCacheKey(std::string_view value) {
	uint64_t hash = 1469598103934665603ull;
	for (const auto ch: value) {
		hash ^= static_cast<uint8_t>(ch);
		hash *= 1099511628211ull;
	}
	return hash;
}

static std::filesystem::path ResolveOverlay(const std::filesystem::path& path) {
	std::error_code ec;
	if (std::filesystem::is_directory(path, ec)) {
		return Common::FindOverlayRoot(path);
	}
	if (!std::filesystem::is_regular_file(path, ec)) {
		Log::WriteToConsoleAndLog(
		    fmt::format("Overlay: skipped missing path: {}\n", Common::PathToString(path)));
		return {};
	}

	auto extension = path.extension().string();
	std::ranges::transform(extension, extension.begin(), [](unsigned char ch) {
		return static_cast<char>(std::tolower(ch));
	});
	if (extension != ".zip") {
		Log::WriteToConsoleAndLog(
		    fmt::format("Overlay: unsupported file type: {}\n", Common::PathToString(path)));
		return {};
	}

	const auto size = std::filesystem::file_size(path, ec);
	if (ec) {
		Log::WriteToConsoleAndLog(
		    fmt::format("Overlay: cannot read {}: {}\n", Common::PathToString(path), ec.message()));
		return {};
	}
	const auto modified = std::filesystem::last_write_time(path, ec);
	if (ec) {
		Log::WriteToConsoleAndLog(
		    fmt::format("Overlay: cannot read {}: {}\n", Common::PathToString(path), ec.message()));
		return {};
	}

	const auto key = Common::PathToString(path) + "|" + std::to_string(size) + "|" +
	                 std::to_string(modified.time_since_epoch().count());
	auto cache_root = std::filesystem::temp_directory_path(ec);
	if (ec) {
		cache_root = path.parent_path() / ".pulseps5-overlays";
	} else {
		cache_root /= "PulsePS5";
		cache_root /= "overlays";
	}
	if (!Common::File::CreateDirectories(cache_root)) {
		Log::WriteToConsoleAndLog(fmt::format("Overlay: cannot create cache folder: {}\n",
		                                      Common::PathToString(cache_root)));
		return {};
	}

	const auto cache = cache_root / fmt::format("{:016x}", OverlayCacheKey(key));
	const auto marker = cache / ".complete";
	if (!Common::File::IsFileExisting(marker)) {
		std::error_code remove_error;
		std::filesystem::remove_all(cache, remove_error);
		std::string error;
		if (!Common::ExtractZip(path, cache, &error)) {
			Log::WriteToConsoleAndLog(fmt::format("Overlay: cannot extract {}: {}\n",
			                                      Common::PathToString(path), error));
			return {};
		}
		Common::File complete;
		if (complete.Create(marker)) {
			uint32_t written = 0;
			complete.Write(key.data(), static_cast<uint32_t>(key.size()), &written);
			complete.Close();
		}
	}
	return Common::FindOverlayRoot(cache);
}

static void Execute(const std::filesystem::path& game_patch) {
	std::thread([game_patch] {
		Common::Singleton<Loader::RuntimeLinker>::Instance()->Execute(game_patch);
	}).detach();
	Libs::Graphics::WindowRun();
	std::quick_exit(0);
}

void Run(const RunOptions& options) {
	if (options.app0_dir.empty()) {
		EXIT("app0 directory is required\n");
	}

	if (options.elf.empty()) {
		EXIT("ELF is required\n");
	}

	const auto         param_json = options.app0_dir / "sce_sys" / "param.json";
	Common::Subsystems subsystems(true);
	Init(options.config, param_json, subsystems);

	PrintSystemInfo();
	std::string title_id;
	Loader::SystemContentParamSfoGetString("TITLE_ID", &title_id);
	if (title_id.empty()) {
		std::string content_id;
		if (Loader::SystemContentParamSfoGetString("CONTENT_ID", &content_id) &&
		    content_id.size() == 36 && content_id[6] == '-' && content_id[16] == '_') {
			title_id = content_id.substr(7, 9);
		}
	}
	if (!title_id.empty()) {
		Log::WriteToConsoleAndLog(fmt::format("Title ID: {}\n", title_id));
	}

	int ok = atexit(KytyClose);
	EXIT_NOT_IMPLEMENTED(ok != 0);

	// Guest threads are still running, so skip KytyClose() and only flush emergency state.
	ok = at_quick_exit(Common::Subsystems::EmergencyShutdownActive);
	EXIT_NOT_IMPLEMENTED(ok != 0);

	// /hostapp mounts the same folder writable.
	Libs::LibKernel::FileSystem::Mount(options.app0_dir, "/app0", true);
	Libs::LibKernel::FileSystem::Mount(options.app0_dir, "/hostapp");

	for (const auto& overlay: options.overlays) {
		const auto root = ResolveOverlay(overlay);
		if (root.empty()) {
			continue;
		}
		Libs::LibKernel::FileSystem::MountOverlay("/app0", root);
		Log::WriteToConsoleAndLog(fmt::format("Overlay: {} -> {}\n", Common::PathToString(overlay),
		                                      Common::PathToString(root)));
	}

	MountSandboxDirs();

	Loader::AddContentLoad(options.addcont_dir, options.addcont, title_id);
	auto* rt = Common::Singleton<Loader::RuntimeLinker>::Instance();
	Libs::InitAll(rt->Symbols());

	LoadElf(options.elf);

	Execute(options.game_patch);
}

} // namespace Emulator
