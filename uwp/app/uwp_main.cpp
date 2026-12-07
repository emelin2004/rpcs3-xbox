// RPCS3 UWP shell for Xbox Series X|S Dev Mode.
//
// On launch it sets up RPCS3's folders in the app's LocalState and shows the controller
// menu (uwp_frontend.cpp): game list, firmware installer, settings. An empty
// LocalState/autoboot file skips the menu and boots the first program in LocalState/boot/
// (or the bundled test ELF) like the earlier test builds, or the XMB if it contains "xmb".
// RPCS3.log goes to LocalState/rpcs3.
// While a game boots or runs the screen shows its frames, or a status color when there are
// none: blue = booting/running, green = exited cleanly, red = boot failed or fatal error.

#include "stdafx.h"
#include <algorithm>
#include <winsock2.h>
#include "winrt_min.h"
#include "uwp_frontend.h"
#include "uwp_launch_link.h"
#include "uwp_localized.h"
#include "uwp_telemetry.h"
#include "uwp_xaml.h"

#include "Emu/System.h"
#include "Emu/system_config.h"
#include "Emu/system_utils.hpp"
#include "Emu/vfs_config.h"
#include "Emu/system_progress.hpp"
#include "Emu/VFS.h"
#include "Emu/Cell/PPUAnalyser.h"
#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/SPUThread.h"
#include "Emu/Cell/lv2/sys_sync.h"
#include "Emu/emu_callbacks.h"
#include "Emu/IdManager.h"
#include "Emu/RSX/Core/RSXRendererFactory.h"
#include "Emu/RSX/GSFrameBase.h"
#include "Emu/RSX/VK/VKGSRender.h"
#include "Emu/Cell/Modules/cellMsgDialog.h"
#include "Emu/Cell/Modules/cellOskDialog.h"
#include "Emu/Cell/Modules/cellSaveData.h"
#include "Emu/Cell/Modules/sceNpTrophy.h"
#include "Emu/Io/Null/null_camera_handler.h"
#include "Emu/Io/Null/null_music_handler.h"
#include "Emu/Io/Null/NullKeyboardHandler.h"
#include "Emu/Io/Null/NullMouseHandler.h"
#include "Emu/Io/KeyboardHandler.h"
#include "Emu/Io/MouseHandler.h"
#include "Emu/Audio/AudioBackend.h"
#include "Emu/Audio/Null/NullAudioBackend.h"
#include "Emu/Audio/Null/null_enumerator.h"
#include "Emu/Audio/XAudio2/XAudio2Backend.h"
#include "uwp_input.h"
#include "Input/pad_thread.h"
#include "Utilities/File.h"
#include "Utilities/Thread.h"
#include "util/logs.hpp"
#include "util/sysinfo.hpp"
#include "util/video_source.h"
#include "Utilities/date_time.h"
#include "Emu/RSX/Overlays/overlay_message.h"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#include <stb_image_write.h>

#include <chrono>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>
#include <unordered_map>
#include <d3d11_1.h>
#include <dxgi1_2.h>

LOG_CHANNEL(vk_drv_log, "DZN");
extern "C" void uwp_heap_guard_open_log(const wchar_t* path);
extern "C" void uwp_lazy_report(char* out, size_t size);
extern "C" void (*uwp_vkshim_log)(const char* where, const char* text);
LOG_CHANNEL(sys_log, "SYS");

extern std::string g_android_executable_dir;
extern std::string g_android_config_dir;
extern std::string g_android_cache_dir;
extern void ppu_precompile(std::vector<std::string>& dir_queue, std::vector<ppu_module<lv2_obj>*>* loaded_modules, bool is_fast_compilation);
extern thread_local bool g_ppu_precompile_prx_only;

extern u32 g_uwp_desc_pool_max; // VKProgramPipeline.cpp
extern bool g_uwp_deferred_shader_compile; // VKProgramPipeline.cpp
extern u32 g_uwp_pipeline_limit; // VKPresent.cpp
extern bool g_uwp_static_pipeline_state; // VKPipelineCompiler.cpp
extern bool g_uwp_pso_library; // VKPipelineCompiler.cpp
extern "C" void* uwp_lazy_lookup(const wchar_t* dll, const char* name); // uwp_lazyresolve.c
namespace rsx { extern u32 g_uwp_rsx_idle_sleep_us; extern bool g_uwp_fifo_partial_line, g_uwp_fifo_retry_cap; } // RSXFIFO.cpp
namespace rsx { extern atomic_t<u64> g_uwp_mem_poll_at_us, g_uwp_mem_poll_max_us; } // RSXThread.cpp
namespace vk { extern bool g_uwp_async_present_copy; } // VKCommandStream.cpp
extern u64 g_uwp_usleep_spin_us; // lv2.cpp
extern bool g_uwp_um_wait; // lv2.cpp
extern u32 g_uwp_spu_llvm_workers; // SPUCommonRecompiler.cpp
extern std::string g_uwp_config_override_path; // System.cpp
namespace pad { extern void (*g_uwp_open_pause_menu)(); } // pad_thread.cpp

namespace
{
	enum class shell_state : u32
	{
		booting,
		running,
		finished,
		failed,
	};

	atomic_t<shell_state> g_state{shell_state::booting};

	// Output size of the emulated display; matches the CoreWindow swapchain.
	constexpr u32 c_display_width = 1920;
	constexpr u32 c_display_height = 1080;

	// Latest frame from the Vulkan renderer, picked up by the UI thread.
	std::mutex g_frame_mutex;
	// First fatal log line since the last boot, shown on the error screen (guarded by g_frame_mutex).
	std::string g_fatal_text;
	void start_background_precompile(u32 ticks);
	void report_stall(u32 ticks);
	bool start_autotest();
	void run_autotest();
	// Triple buffer: the emulator fills g_frame_spare without the lock and swaps it into
	// g_frame_pixels; the render loop swaps that out into its own buffer, so neither side
	// holds the lock during an 8 MB copy.
	std::vector<u8> g_frame_pixels, g_frame_spare;
	std::mutex g_frame_spare_mutex; // only the emulator side; guards g_frame_spare
	u32 g_frame_width = 0, g_frame_height = 0;
	u64 g_frame_serial = 0;

	void save_screenshot(std::vector<u8> data, u32 width, u32 height, bool is_bgra);

	// Stand-in for the desktop game window: fixed size, no native handle. The Vulkan
	// renderer presents through swapchain_UWP, which calls uwp_present_frame().
	class uwp_gs_frame final : public GSFrameBase
	{
	public:
		void close() override {}
		void reset() override {}
		bool shown() override { return true; }
		void hide() override {}
		void show() override {}
		void toggle_fullscreen() override {}
		// No native window, so it fits any backend: report the current one so it is always reused.
		video_renderer renderer() const override { return rsx::resolve_render_backend_type(g_cfg.video.renderer); }

		void delete_context(draw_context_t) override {}
		draw_context_t make_context() override { return nullptr; }
		void set_current(draw_context_t) override {}
		void flip(draw_context_t, bool) override {}
		int client_width() override { return c_display_width; }
		int client_height() override { return c_display_height; }
		f64 client_display_rate() override { return 60.0; }
		bool has_alpha() override { return false; }

		display_handle_t handle() const override { return nullptr; }

		bool can_consume_frame() const override { return false; }
		void present_frame(std::vector<u8>&&, u32, u32, u32, bool) const override {}
		void take_screenshot(std::vector<u8>&& data, u32 width, u32 height, bool is_bgra) override
		{
			std::thread([data = std::move(data), width, height, is_bgra]() mutable { save_screenshot(std::move(data), width, height, is_bgra); }).detach();
		}

		void update_title(double) override {}
	};

	// The emulator thread plays the role of desktop RPCS3's Qt main thread: requests from
	// other threads are queued and run by its loop, never on the requesting thread (the
	// emulation join thread would otherwise wait on itself during shutdown).
	DWORD g_main_thread_id = 0;
	std::mutex g_main_queue_mutex;
	std::deque<std::pair<std::function<void()>, atomic_t<u32>*>> g_main_queue;

	void run_main_thread_queue()
	{
		while (true)
		{
			std::pair<std::function<void()>, atomic_t<u32>*> item;
			{
				std::lock_guard lock(g_main_queue_mutex);
				if (g_main_queue.empty())
					return;
				item = std::move(g_main_queue.front());
				g_main_queue.pop_front();
			}

			item.first();
			if (item.second)
			{
				*item.second = true;
				item.second->notify_one();
			}
		}
	}
	std::string g_local_dir; // LocalState, with trailing slash
	std::string g_storage_root; // folder on the big drive chosen by choose_cache_dir ("E:/RPCS3/"), empty = LocalState

	// The pause menu's Screenshot: a PNG next to the caches on the big drive (E:/RPCS3/screenshots/<title id>/),
	// where a PC can read it, or in LocalState without one. Called on a thread of its own.
	void save_screenshot(std::vector<u8> data, u32 width, u32 height, bool is_bgra)
	{
		if (data.size() < usz{width} * height * 4)
			return;
		u32* px = reinterpret_cast<u32*>(data.data());
		for (usz i = 0, n = usz{width} * height; i < n; i++)
			px[i] = (is_bgra ? ((px[i] & 0xFF) << 16) | (px[i] & 0xFF00) | ((px[i] >> 16) & 0xFF) : px[i]) | 0xFF000000;

		const std::string id = Emu.GetTitleID();
		const std::string dir = (g_storage_root.empty() ? g_local_dir : g_storage_root) + "screenshots/" + (id.empty() ? std::string() : id + "/");
		const std::string path = dir + (id.empty() ? "" : id + "_") + date_time::current_time_narrow<'_'>() + ".png";
		std::vector<u8> png;
		const bool encoded = fs::create_path(dir) && stbi_write_png_to_func([](void* ctx, void* bytes, int size)
		{
			auto& out = *static_cast<std::vector<u8>*>(ctx);
			out.insert(out.end(), static_cast<u8*>(bytes), static_cast<u8*>(bytes) + size);
		}, &png, static_cast<int>(width), static_cast<int>(height), 4, data.data(), static_cast<int>(width * 4));
		if (!encoded || !fs::write_file(path, fs::rewrite, png))
		{
			sys_log.error("UWP: could not save the screenshot to %s (%s)", path, fs::g_tls_error);
			rsx::overlays::queue_message(std::string("Couldn't save the screenshot"));
			return;
		}
		sys_log.success("UWP: screenshot saved to %s (%ux%u, %u KB)", path, width, height, png.size() >> 10);
		rsx::overlays::queue_message(std::string("Screenshot saved to " + path));
	}

	// The app's own storage on the Xbox (LocalState, drive Q:) has only a few MB free, far too
	// little for the PPU/SPU/shader caches (hundreds of MB for the XMB alone). Put the cache on
	// the drive with the most free space (USB or the dev drive) when one has at least 2 GB;
	// LocalState/storage can name a folder instead, or say "local" to keep it in LocalState.
	std::string choose_cache_dir()
	{
		const std::string local_cache = g_local_dir + "rpcs3/cache/";
		g_android_cache_dir = local_cache;
		std::string note;
		fs::device_stat st{};
		if (fs::statfs(g_local_dir, st))
			note += fmt::format("LocalState %llu MB free of %llu MB", st.avail_free >> 20, st.total_size >> 20);

		std::string choice;
		if (fs::file f{g_local_dir + "storage"})
		{
			choice = fmt::trim(f.to_string(), " \t\r\n");
			if (choice == "local")
				return note + "; cache in LocalState (LocalState/storage says local)";
			if (!choice.empty() && choice.back() != '/' && choice.back() != '\\')
				choice += '/';
		}

		if (choice.empty())
		{
			u64 best = 2ull << 30;
			for (char d = 'D'; d <= 'Z'; d++)
			{
				const std::string root = fmt::format("%c:/", d);
				if (root[0] == g_local_dir[0] || !fs::is_dir(root) || !fs::statfs(root, st))
					continue;
				note += fmt::format("; %s %llu MB free of %llu MB", root, st.avail_free >> 20, st.total_size >> 20);
				if (st.avail_free > best)
				{
					best = st.avail_free;
					choice = root + "RPCS3/";
				}
			}
		}

		if (choice.empty())
			return note + "; no drive with 2 GB free, cache in LocalState";

		const std::string dir = choice + "cache/";
		if (!fs::create_path(dir) || !fs::write_file(dir + "write_test", fs::rewrite, std::string_view("ok")))
			return note + fmt::format("; cannot write to %s (%s), cache in LocalState", dir, fs::g_tls_error);
		fs::remove_file(dir + "write_test");
		g_android_cache_dir = dir;
		g_storage_root = choice;
		rpcs3::utils::g_uwp_savestates_dir = choice + "savestates/";

		// The old cache in LocalState only takes the space the rest of the app needs.
		if (fs::is_dir(local_cache))
			fs::remove_all(local_cache, true, true);
		return note + "; cache on " + dir;
	}


	// Shown as a loading screen while place_hdd moves dev_hdd0 (the menu is not up yet).
	atomic_t<bool> g_hdd_moving{false};
	atomic_t<u64> g_hdd_moved_bytes{0};

	// Copies every file under src to the same place under dst, keeping a file already in dst
	// unless the one in src is newer. Each file is copied to a .part name and renamed when
	// complete, so a move cut off midway never leaves a half file that looks finished.
	// Returns false at the first file that cannot be copied.
	bool copy_tree(const std::string& src, const std::string& dst, u64& files, u64& bytes)
	{
		if (!fs::create_path(dst))
		{
			sys_log.error("UWP: cannot create %s (%s)", dst, fs::g_tls_error);
			return false;
		}

		for (const auto& entry : fs::dir(src))
		{
			if (entry.name == "." || entry.name == "..")
				continue;

			if (entry.is_directory)
			{
				if (!copy_tree(src + entry.name + "/", dst + entry.name + "/", files, bytes))
					return false;
				continue;
			}

			fs::stat_t have{};
			if (fs::get_stat(dst + entry.name, have) && !have.is_directory && have.mtime >= entry.mtime)
				continue;

			const std::string part = dst + entry.name + ".rpcs3part";
			if (!fs::copy_file(src + entry.name, part, true) || !fs::rename(part, dst + entry.name, true))
			{
				sys_log.error("UWP: cannot copy %s%s to %s (%s)", src, entry.name, dst, fs::g_tls_error);
				fs::remove_file(part);
				return false;
			}

			files++;
			if ((bytes >> 30) != ((bytes + entry.size) >> 30))
				sys_log.always()("UWP: moving dev_hdd0: %llu MB so far", (bytes + entry.size) >> 20);
			bytes += entry.size;
			g_hdd_moved_bytes += entry.size;
		}

		return true;
	}

	// The PS3 hard drive (dev_hdd0: installed games, game data, saves, licenses) used to live in
	// LocalState like the rest of the config. LocalState shares a nearly full volume on the Xbox
	// (2 MB free in the user's log), so games died with "Not enough space on the device" as soon
	// as they wrote game data. dev_hdd0 now lives on the big drive next to the cache (moved there
	// once from LocalState, newer files win) and LocalState/hdd_home remembers where. Without that
	// drive games and package installs are refused (g_no_storage) rather than run from LocalState;
	// LocalState/storage "local" allows LocalState on purpose. dev_hdd1 (a scratch cache) follows
	// the cache drive. The mounts are written to vfs.yml, which Emu.Init reads on every boot.
	std::string g_no_storage;
	std::string place_hdd()
	{
		const std::string local_hdd0 = g_android_config_dir + "dev_hdd0/";
		const std::string local_hdd1 = g_android_config_dir + "dev_hdd1/";
		const std::string home_file = g_local_dir + "hdd_home";
		bool local_wanted = false; // LocalState/storage says "local"
		if (fs::file f{g_local_dir + "storage"})
			local_wanted = fmt::trim(f.to_string(), " \t\r\n") == "local";

		std::string home;
		if (fs::file f{home_file})
			home = fmt::trim(f.to_string(), " \t\r\n");
		if (home.empty() && !g_storage_root.empty())
			home = g_storage_root + "dev_hdd0/";

		std::string note;
		bool use_home = !home.empty();
		if (use_home && !fs::is_dir(home.substr(0, 3)))
		{
			note = fmt::format("dev_hdd0 is on %s, which is not connected", home);
			use_home = false;
		}
		else if (!use_home)
		{
			note = "no drive with 2 GB free for dev_hdd0";
		}

		if (use_home && fs::is_dir(local_hdd0))
		{
			u64 files = 0, bytes = 0;
			sys_log.always()("UWP: moving dev_hdd0 from LocalState to %s", home);
			g_hdd_moving = true;
			const bool copied = copy_tree(local_hdd0, home, files, bytes);
			g_hdd_moving = false;
			if (copied)
			{
				fs::remove_all(local_hdd0, true, true);
				note = fmt::format("moved dev_hdd0 from LocalState to %s (%llu files, %llu MB)", home, files, bytes >> 20);
			}
			else
			{
				note = fmt::format("could not move dev_hdd0 to %s (see above)", home);
				use_home = false;
			}
		}

		if (use_home && !fs::is_file(home_file))
			fs::write_file(home_file, fs::rewrite, home);

		if (!use_home && !local_wanted)
		{
			g_no_storage = "Games need a USB drive (or external hard drive) connected to the Xbox. "
				"The app's own storage is far too small for games and saves.\n\n"
				"Connect the drive and restart the app.";
			if (!home.empty())
				g_no_storage += fmt::format(" Your games and saves are on %s.", home.substr(0, 2));
		}

		// Emu.Init refuses (fatal) a VFS path that isn't the default and doesn't exist yet.
		if (use_home)
			fs::create_path(home);
		if (!g_storage_root.empty())
			fs::create_path(g_storage_root + "dev_hdd1/");

		g_cfg_vfs.load();
		if (use_home)
			g_cfg_vfs.dev_hdd0.from_string(home);
		else
			g_cfg_vfs.dev_hdd0.from_default();
		if (!g_storage_root.empty())
			g_cfg_vfs.dev_hdd1.from_string(g_storage_root + "dev_hdd1/");
		else
			g_cfg_vfs.dev_hdd1.from_default();
		g_cfg_vfs.save();

		if (!g_storage_root.empty() && fs::is_dir(local_hdd1))
			fs::remove_all(local_hdd1, true, true);

		if (!note.empty())
			note += "; ";
		note += fmt::format("dev_hdd0 on %s, dev_hdd1 on %s", g_cfg_vfs.get(g_cfg_vfs.dev_hdd0), g_cfg_vfs.get(g_cfg_vfs.dev_hdd1));
		if (!g_no_storage.empty())
			note += "; games are blocked until a drive is connected";
		return note;
	}

	std::string wide_to_utf8(const wchar_t* s)
	{
		const int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
		std::string out(std::max(n, 1) - 1, '\0');
		WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
		return out;
	}

	std::string get_local_state_dir()
	{
		using namespace winrt_min;
		IApplicationDataStatics* statics = nullptr;
		IApplicationData* data = nullptr;
		IInspectable* folder = nullptr;
		IStorageItem* item = nullptr;
		HSTRING path = nullptr;
		std::string result;

		if (SUCCEEDED(get_factory(L"Windows.Storage.ApplicationData", IID_IApplicationDataStatics, &statics)) &&
			SUCCEEDED(statics->get_Current(&data)) && SUCCEEDED(data->get_LocalFolder(&folder)) &&
			SUCCEEDED(folder->QueryInterface(IID_IStorageItem, reinterpret_cast<void**>(&item))) && SUCCEEDED(item->get_Path(&path)))
		{
			result = wide_to_utf8(WindowsGetStringRawBuffer(path, nullptr));
			std::replace(result.begin(), result.end(), '\\', '/');
			result += '/';
		}

		if (path) WindowsDeleteString(path);
		if (item) item->Release();
		if (folder) folder->Release();
		if (data) data->Release();
		if (statics) statics->Release();
		return result;
	}

	std::string get_package_dir()
	{
		std::wstring buf(MAX_PATH * 4, L'\0');
		const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
		buf.resize(n);
		std::string dir = wide_to_utf8(buf.c_str());
		std::replace(dir.begin(), dir.end(), '\\', '/');
		dir.resize(dir.rfind('/') + 1);
		return dir;
	}

	extern "C" void uwp_heap_guard_summary(char* buf, std::size_t size, unsigned top);
	extern "C" void uwp_d3d12_watch_summary(char* buf, std::size_t size);

	// What the committed memory of this process is, by kind, from a walk of the address space.
	// Guest memory is counted in the sudo view only (the base view maps the same sections).
	void log_memory_breakdown()
	{
		const u64 base = reinterpret_cast<u64>(vm::g_base_addr), sudo = reinterpret_cast<u64>(vm::g_sudo_addr);
		const u64 exec = reinterpret_cast<u64>(vm::g_exec_addr), stat = reinterpret_cast<u64>(vm::g_stat_addr);
		auto in = [](u64 a, u64 start, u64 size) { return a >= start && a < start + size; };

		u64 guest = 0, guest_base = 0, exec_table = 0, stat_area = 0, jit = 0, mapped = 0, priv = 0, image = 0, total = 0;
		u64 biggest_priv = 0, biggest_priv_addr = 0;
		std::unordered_map<u64, u64> priv_by_base; // committed private bytes per allocation

		for (u64 addr = 0x10000; addr < 0x7fff'ffff'0000;)
		{
			MEMORY_BASIC_INFORMATION mem{};
			if (!VirtualQuery(reinterpret_cast<void*>(addr), &mem, sizeof(mem)))
				break;

			const u64 start = reinterpret_cast<u64>(mem.BaseAddress), size = mem.RegionSize;
			addr = start + size;

			if (mem.State != MEM_COMMIT)
				continue;

			if (in(start, base, 0x1'0000'0000))
			{
				guest_base += size;
				continue;
			}

			total += size;

			if (in(start, sudo, 0x1'0000'0000))
				guest += size;
			else if (in(start, exec, 0x2'0000'0000))
				exec_table += size;
			else if (in(start, stat, 0x1'0000'0000))
				stat_area += size;
			else if (mem.Type == MEM_IMAGE)
				image += size;
			else if (mem.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))
				jit += size;
			else if (mem.Type == MEM_MAPPED)
				mapped += size;
			else
			{
				priv += size;
				priv_by_base[reinterpret_cast<u64>(mem.AllocationBase)] += size;
				if (size > biggest_priv)
					biggest_priv = size, biggest_priv_addr = start;
			}
		}

		constexpr double mb = 1048576.0;
		sys_log.notice("UWP memory: committed %.0f MB = guest %.0f (base view %.0f) + PPU exec table %.0f + stat %.0f + JIT code %.0f + other mapped %.0f + private %.0f (largest %.0f at 0x%x) + images %.0f",
			total / mb, guest / mb, guest_base / mb, exec_table / mb, stat_area / mb, jit / mb, mapped / mb, priv / mb, biggest_priv / mb, biggest_priv_addr, image / mb);

		// Private memory by allocation size (heap segments, D3D12 heaps, big buffers), and the largest ones.
		static constexpr u64 bucket_limits[] = {0x10'0000, 0x100'0000, 0x400'0000, ~0ull};
		static constexpr const char* bucket_names[] = {"<1 MB", "1-16 MB", "16-64 MB", ">=64 MB"};
		u64 bucket_bytes[4]{}, bucket_count[4]{};
		std::vector<std::pair<u64, u64>> largest;
		for (const auto& [alloc_base, bytes] : priv_by_base)
		{
			u32 b = 0;
			while (bytes >= bucket_limits[b])
				b++;
			bucket_bytes[b] += bytes;
			bucket_count[b]++;
			largest.emplace_back(bytes, alloc_base);
		}
		std::sort(largest.begin(), largest.end(), std::greater<>());
		std::string text;
		for (u32 b = 0; b < 4; b++)
			fmt::append(text, "%s%s: %u allocs %.0f MB", b ? ", " : "", bucket_names[b], bucket_count[b], bucket_bytes[b] / mb);
		text += " | largest:";
		for (usz i = 0; i < std::min<usz>(largest.size(), 8); i++)
			fmt::append(text, " %.1f MB@0x%x", largest[i].first / mb, largest[i].second);
		sys_log.notice("UWP private memory: %s", text);

		char heap[1024];
		uwp_heap_guard_summary(heap, sizeof(heap), 12);
		sys_log.notice("UWP heap: %s", heap);

		char d3d12[1536];
		uwp_d3d12_watch_summary(d3d12, sizeof(d3d12));
		sys_log.notice("UWP D3D12: %s", d3d12);
	}

	UINT64 get_app_memory_usage(UINT64* limit = nullptr)
	{
		// The compile gate asks for every compile job; keep the factory instead of looking it up each time.
		static winrt_min::IMemoryManagerStatics* const mm = []
		{
			winrt_min::IMemoryManagerStatics* p = nullptr;
			return SUCCEEDED(winrt_min::get_factory(L"Windows.System.MemoryManager", winrt_min::IID_IMemoryManagerStatics, &p)) ? p : nullptr;
		}();
		UINT64 usage = 0;
		if (mm)
		{
			mm->get_AppMemoryUsage(&usage);
			if (limit)
				mm->get_AppMemoryUsageLimit(limit);
		}
		return usage;
	}

	void log_app_memory(std::string_view when)
	{
		UINT64 limit = 0;
		const UINT64 usage = get_app_memory_usage(&limit);
		sys_log.notice("UWP: app memory %.3f GB of %.3f GB (%s)", usage / 1073741824.0, limit / 1073741824.0, when);
		log_memory_breakdown();
		// Also in a small file of its own: the console ends an app silently when it runs out of
		// memory, and RPCS3.log may have stopped at its size cap long before that.
		if (fs::file f{g_local_dir + "memory.log", fs::write + fs::create + fs::append})
			f.write(fmt::format("%.1f s: app memory %.3f GB of %.3f GB (%s)\n", get_system_time() / 1'000'000., usage / 1073741824.0, limit / 1073741824.0, when));
	}

	// While a game runs: logs app memory every second when it moved by 64 MB or more, else every 10 s.
	// The console ends an app silently when it goes over its limit, so the log keeps the trend.
	bool g_mem_watch = true; // an empty LocalState/no_mem_watch turns the poll off

	void watch_app_memory(u32 ticks)
	{
		static UINT64 s_last = 0;
		if (ticks % 100 || !g_mem_watch)
			return;
		const u64 start = get_system_time();
		const UINT64 usage = get_app_memory_usage();
		const auto done = [&]() { const u64 t = get_system_time(); rsx::g_uwp_mem_poll_at_us = t; rsx::g_uwp_mem_poll_max_us.fetch_op([&](u64& v) { v = std::max(v, t - start); }); };
		const UINT64 diff = usage > s_last ? usage - s_last : s_last - usage;
		if (diff >= (64ull << 20) || ticks % 1000 == 0)
		{
			s_last = usage;
			log_app_memory("running");
		}
		done();
	}

	// Pick what to boot: first file in LocalState/boot/, else the bundled test ELF (a GCM triangle).
	std::string find_boot_target()
	{
		const std::string boot_dir = g_local_dir + "boot/";
		fs::create_dir(boot_dir);

		for (const auto& entry : fs::dir(boot_dir))
		{
			if (!entry.is_directory && entry.name != "." && entry.name != "..")
			{
				return boot_dir + entry.name;
			}
		}

		return get_package_dir() + "test/gs_gcm_basic_triangle.elf";
	}

	// What an autoboot file or a launch link names: "xmb", an installed game's title ID (BLUS12345), or
	// a game folder, .iso or program that exists. Empty for anything else.
	std::string resolve_boot_target(const std::string& what)
	{
		if (what == "xmb")
			return g_cfg_vfs.get_dev_flash() + "vsh/module/vsh.self";
		const std::string hdd0_game = g_cfg_vfs.get(g_cfg_vfs.dev_hdd0) + "game/" + what;
		if (what.size() == 9 && fs::is_dir(hdd0_game))
			return hdd0_game;
		if (!what.empty() && fs::exists(what))
			return what;
		return {};
	}

	// ---- Launch links (uwp_launch_link.h) ----
	// The UI thread hands over the link of an activation; the emulator thread boots its game when no other
	// runs (stopping the one that does), and once that game has ended for good it sends the player back to
	// the frontend (uwp_xaml::request_return), which closes the app.
	std::mutex g_link_mutex;
	std::optional<uwp_launch_link::request> g_link_request; // the newest link, not served yet

	struct link_session
	{
		std::string target;  // what the link booted
		std::string on_exit; // the frontend's link, empty: stay in the app
		bool ran = false;    // the game ran since (a failed boot has nothing to go back from)
		u32 stopped_ticks = 0;
		bool switching = false; // stopping the running game for the next link's
	};
	link_session g_link; // emulator thread

	// UI thread.
	void on_launch_link(const std::string& link)
	{
		uwp_launch_link::request req = uwp_launch_link::parse(link);
		std::lock_guard lock(g_link_mutex);
		g_link_request = std::move(req);
	}

	// Emulator thread, every tick of the main loop (10 ms).
	void serve_launch_link()
	{
		std::optional<uwp_launch_link::request> next;
		{
			std::lock_guard lock(g_link_mutex);
			next = g_link_request;
		}
		const auto take = [&]()
		{
			std::lock_guard lock(g_link_mutex);
			if (g_link_request && g_link_request->target == next->target)
				g_link_request.reset();
		};

		if (next && next->target.empty())
		{
			// "rpcs3:" alone: the activation only brought the app to the front.
			take();
		}
		else if (next)
		{
			std::string target = resolve_boot_target(next->target);
			if (target.empty())
				target = next->target; // missing: the boot error names it

			if (Emu.IsStopped(true))
			{
				take();
				sys_log.notice("UWP: launch link: booting '%s'%s", target, next->on_exit.empty() ? "" : ", then back to " + next->on_exit);
				g_link = {target, next->on_exit};
				if (!uwp_frontend::boot_as_game(target))
					g_link = {}; // the menu shows why; the player is in the app now
			}
			else if (target == g_link.target && !Emu.IsStopped())
			{
				// The game it plays already: the activation brought it back to the front. (While that game
				// is stopping, the link waits and boots it again.)
				take();
				g_link.on_exit = next->on_exit;
			}
			else if (!g_link.switching && !Emu.IsStopped())
			{
				sys_log.notice("UWP: launch link for '%s' while '%s' runs: stopping that first", target, Emu.GetBoot());
				g_link.switching = true;
				Emu.GracefulShutdown(false, true);
			}
			// Else the running game is stopping: boot on a later tick.
			return;
		}

		// The game the link started has ended for good: back to the frontend.
		if (g_link.target.empty() || g_link.switching)
			return;
		if (!Emu.IsStopped(true))
		{
			g_link.ran |= Emu.IsRunning() || Emu.IsPaused();
			g_link.stopped_ticks = 0;
			return;
		}
		// Stopped for 2 s: a restart or "save state and go on" boots again much sooner.
		if (++g_link.stopped_ticks < 200)
			return;
		// Only from a game that ran and didn't crash: a failed start or a fatal error keeps its message on screen.
		const bool back = g_link.ran && !g_link.on_exit.empty() && g_state != shell_state::failed;
		sys_log.notice("UWP: '%s' from the launch link ended, %s", g_link.target, back ? "back to " + g_link.on_exit : std::string("staying in the app"));
		if (back)
			uwp_xaml::request_return(g_link.on_exit);
		g_link = {};
	}

	void create_callbacks()
	{
		g_emu_callbacks.update_emu_settings = []() {};
		g_emu_callbacks.save_emu_settings = []()
		{
			Emulator::SaveSettings(g_cfg.to_string(), Emu.GetTitleID());
		};

		g_emu_callbacks.try_to_quit = [](bool force_quit, std::function<void()> on_exit) -> bool
		{
			if (force_quit)
			{
				if (on_exit)
					on_exit();
				g_state = shell_state::finished;
				return true;
			}
			return false;
		};

		g_emu_callbacks.call_from_main_thread = [](std::function<void()> func, atomic_t<u32>* wake_up)
		{
			if (GetCurrentThreadId() == g_main_thread_id)
			{
				func();
				if (wake_up)
				{
					*wake_up = true;
					wake_up->notify_one();
				}
				return;
			}

			std::lock_guard lock(g_main_queue_mutex);
			g_main_queue.emplace_back(std::move(func), wake_up);
		};

		g_emu_callbacks.init_kb_handler = []()
		{
			ensure(g_fxo->init<KeyboardHandlerBase, NullKeyboardHandler>(Emu.DeserialManager()));
		};
		g_emu_callbacks.init_mouse_handler = []()
		{
			ensure(g_fxo->init<MouseHandlerBase, NullMouseHandler>(Emu.DeserialManager()));
		};
		g_emu_callbacks.init_pad_handler = [](std::string_view title_id)
		{
			ensure(g_fxo->init<named_thread<pad_thread>>(nullptr, nullptr, title_id));
		};

		g_emu_callbacks.get_audio = []() -> std::shared_ptr<AudioBackend>
		{
			if (g_cfg.audio.renderer == audio_renderer::xaudio)
			{
				std::shared_ptr<AudioBackend> xaudio = std::make_shared<XAudio2Backend>();
				if (xaudio->Initialized())
					return xaudio;
				sys_log.error("UWP: XAudio2 failed to start, no sound");
			}
			return std::make_shared<NullAudioBackend>();
		};
		g_emu_callbacks.get_audio_enumerator = [](u64) -> std::shared_ptr<audio_device_enumerator> { return std::make_shared<null_enumerator>(); };

		// The RSX thread picks the backend (Vulkan or Null) from g_cfg.video.renderer itself.
		g_emu_callbacks.init_gs_render = [](utils::serial* ar) { rsx::create_render_thread(ar); };
		g_emu_callbacks.close_gs_frame = []() {};
		g_emu_callbacks.get_gs_frame = []() -> std::unique_ptr<GSFrameBase> { return std::make_unique<uwp_gs_frame>(); };
		g_emu_callbacks.replace_gs_frame = []() -> std::unique_ptr<GSFrameBase> { return std::make_unique<uwp_gs_frame>(); };
		g_emu_callbacks.get_camera_handler = []() -> std::shared_ptr<camera_handler_base> { return std::make_shared<null_camera_handler>(); };
		g_emu_callbacks.get_music_handler = []() -> std::shared_ptr<music_handler_base> { return std::make_shared<null_music_handler>(); };

		g_emu_callbacks.get_msg_dialog = []() -> std::shared_ptr<MsgDialogBase> { return {}; };
		g_emu_callbacks.get_osk_dialog = []() -> std::shared_ptr<OskDialogBase> { return {}; };
		g_emu_callbacks.get_save_dialog = []() -> std::unique_ptr<SaveDialogBase> { return {}; };
		g_emu_callbacks.get_sendmessage_dialog = []() -> std::shared_ptr<SendMessageDialogBase> { return {}; };
		g_emu_callbacks.get_recvmessage_dialog = []() -> std::shared_ptr<RecvMessageDialogBase> { return {}; };
		g_emu_callbacks.get_trophy_notification_dialog = []() -> std::unique_ptr<TrophyNotificationBase> { return {}; };

		g_emu_callbacks.on_run = [](bool)
		{
			{
				std::lock_guard lock(g_frame_mutex);
				g_fatal_text.clear();
			}
			g_state = shell_state::running;
			uwp_telemetry::on_game_started();
			uwp_frontend::on_emulation_started();
		};
		g_emu_callbacks.on_pause = []() {};
		g_emu_callbacks.on_resume = []() {};
		g_emu_callbacks.on_stop = []()
		{
			if (g_state != shell_state::failed)
				g_state = shell_state::finished;
			// The game's session so far as RPCS3.game.log (also copied at the next launch, for runs
			// that end without a stop: the app closed or killed).
			if (const std::string& id = Emu.GetTitleID(); id.size() == 9 && id[0] >= 'A' && id[0] <= 'Z')
			{
				logs::listener::sync_all();
				fs::copy_file(g_android_config_dir + "RPCS3.log", g_android_config_dir + "RPCS3.game.log", true);
			}
			uwp_telemetry::on_game_stopped();
			uwp_frontend::on_emulation_stopped();
		};
		g_emu_callbacks.on_ready = []() {};
		// Called on the Stop Watchdog thread after 10 s (25 s while held). Desktop RPCS3 asks whether to keep
		// waiting. Here F1, GTA V and Portal 2 got the error screen at a normal game exit (.73-.75), with RSX
		// or the pipeline cache saver still busy; saves to the USB drive took up to 34 s in F1. Wait up to a minute;
		// the watchdog is aborted once the stop is through.
		g_emu_callbacks.on_emulation_stop_no_response = [](std::shared_ptr<atomic_t<bool>> closed, int seconds)
		{
			if (closed && *closed)
				return;
			sys_log.error("UWP: stopping the emulator takes more than %d s, waiting up to 60 s", seconds);
			for (int ms = seconds * 1000; ms < 60'000; ms += 100)
			{
				if (thread_ctrl::state() == thread_state::aborting)
				{
					sys_log.warning("UWP: the emulator stopped after about %d s", ms / 1000);
					return;
				}
				thread_ctrl::wait_for(100'000);
			}
			sys_log.fatal("Stopping emulator took too long; some thread has probably deadlocked.");
			g_state = shell_state::failed;
		};
		g_emu_callbacks.on_save_state_progress = [](std::shared_ptr<atomic_t<bool>>, stx::shared_ptr<utils::serial>, stx::atomic_ptr<std::string>*, std::shared_ptr<void>) {};
		g_emu_callbacks.enable_disc_eject = [](bool) {};
		g_emu_callbacks.enable_disc_insert = [](bool) {};
		g_emu_callbacks.on_missing_fw = []() { sys_log.error("UWP: PS3 firmware is not installed."); };
		g_emu_callbacks.handle_taskbar_progress = [](s32, s32) {};

		g_emu_callbacks.get_localized_string = uwp_localized_string;
		g_emu_callbacks.get_localized_u32string = uwp_localized_u32string;
		g_emu_callbacks.get_localized_setting = uwp_localized_setting;
		g_emu_callbacks.get_photo_path = [](std::string_view) -> std::string { return {}; };
		g_emu_callbacks.play_sound = [](const std::string&, std::optional<f32>) {};
		g_emu_callbacks.get_image_info = [](const std::string&, std::string&, s32&, s32&, s32&) { return false; };
		g_emu_callbacks.get_scaled_image = [](const std::string&, s32, s32, s32&, s32&, u8*, bool) { return false; };
		g_emu_callbacks.get_font_dirs = []() { return std::vector<std::string>{get_package_dir() + "fonts/"}; };
		g_emu_callbacks.on_install_pkgs = [](const std::vector<std::string>&, bool) { return false; };
		g_emu_callbacks.add_breakpoint = [](u32) {};
		g_emu_callbacks.display_sleep_control_supported = []() { return false; };
		g_emu_callbacks.enable_display_sleep = [](bool) {};
		g_emu_callbacks.check_microphone_permissions = []() {};
		g_emu_callbacks.make_video_source = []() -> std::unique_ptr<video_source> { return nullptr; };
		g_emu_callbacks.enable_gamemode = [](bool) {};
		// No built-in settings for single games: they are listed in uwp/GAME_SETTINGS.md and set per game
		// from the Games tab. Emulator::Load calls this unconditionally, so it has to stay set.
		g_emu_callbacks.get_database_config = [](const std::string&) -> std::string { return {}; };

		// Desktop resolves paths with Qt's canonicalFilePath (forward slashes, no trailing slash,
		// empty if missing). Boot code relies on that, e.g. "/dev_flash" + path.substr(resolved
		// dev_flash size) for firmware executables, which lost its '/' with the default callback.
		g_emu_callbacks.resolve_path_may_not_exist = [](std::string_view sv) -> std::string
		{
			std::string path(sv);
			std::replace(path.begin(), path.end(), '\\', '/');
			while (path.size() > 1 && path.back() == '/' && !(path.size() == 3 && path[1] == ':'))
				path.pop_back();
			return path;
		};
		g_emu_callbacks.resolve_path = [](std::string_view sv) -> std::string
		{
			if (!fs::exists(std::string(sv)))
				return {};
			return g_emu_callbacks.resolve_path_may_not_exist(sv);
		};
	}

	DWORD WINAPI emulator_thread(void*)
	{
		{
			g_local_dir = get_local_state_dir();

			// Desktop RPCS3 starts Winsock in main(); without it every guest socket call fails
			// with WSANOTINITIALISED (10093), which sys_net treats as fatal (seen in the XMB).
			{
				WSADATA wsa_data{};
				const int wsa_res = ::WSAStartup(MAKEWORD(2, 2), &wsa_data);
				if (wsa_res != 0)
					OutputDebugStringA("UWP: WSAStartup failed\n");
			}
			{
				const std::string guard_log = g_local_dir + "heap_guard.log";
				// Kept for telemetry: the guard fails fast, so its log is the only record of such an end.
				fs::rename(guard_log, g_local_dir + "heap_guard.prev.log", true);
				std::wstring wpath(guard_log.size() + 1, L'\0');
				wpath.resize(::MultiByteToWideChar(CP_UTF8, 0, guard_log.c_str(), -1, wpath.data(), static_cast<int>(wpath.size())));
				uwp_heap_guard_open_log(wpath.c_str());
			}
			g_android_executable_dir = get_package_dir();
			g_android_config_dir = g_local_dir + "rpcs3/";
			const std::string storage_note = choose_cache_dir();
			fs::create_path(g_android_config_dir);
			fs::create_path(g_android_cache_dir);

			// Overlay UI icons ship in the package; RPCS3 looks for them in its config dir.
			const std::string icons_src = get_package_dir() + "Icons/ui/";
			const std::string icons_dst = g_android_config_dir + "Icons/ui/";
			fs::create_path(icons_dst);
			for (const auto& entry : fs::dir(icons_src))
			{
				if (!entry.is_directory && !fs::is_file(icons_dst + entry.name))
					fs::copy_file(icons_src + entry.name, icons_dst + entry.name, false);
			}

			// Keep the previous run's logs: after a crash the app is usually started again, which used
			// to overwrite the only record of it.
			fs::rename(g_android_config_dir + "RPCS3.log", g_android_config_dir + "RPCS3.prev.log", true);
			fs::rename(g_local_dir + "mesa.log", g_local_dir + "mesa.prev.log", true);
			fs::rename(g_local_dir + "memory.log", g_local_dir + "memory.prev.log", true);
			// The last run that booted a game is also kept as RPCS3.game.log, so app restarts and
			// menu-only runs after a play session don't rotate its log away.
			if (fs::file prev{g_android_config_dir + "RPCS3.prev.log"})
			{
				static constexpr std::string_view marker = "} SYS: Serial: ";
				std::string buf(4 << 20, '\0');
				usz keep = 0;
				bool game = false;
				while (!game)
				{
					const usz n = prev.read(buf.data() + keep, buf.size() - keep);
					if (!n)
						break;
					const std::string_view view(buf.data(), keep + n);
					for (usz pos = view.find(marker); pos != umax && !game; pos = view.find(marker, pos + 1))
						game = pos + marker.size() < view.size() && view[pos + marker.size()] >= 'A' && view[pos + marker.size()] <= 'Z';
					keep = std::min<usz>(view.size(), marker.size());
					std::memmove(buf.data(), view.data() + view.size() - keep, keep);
				}
				prev.close();
				if (game)
					fs::copy_file(g_android_config_dir + "RPCS3.prev.log", g_android_config_dir + "RPCS3.game.log", true);
			}
			static std::unique_ptr<logs::listener> log_file = logs::make_file_listener(g_android_config_dir + "RPCS3.log", 256 * 1024 * 1024);
			// Hands the lines logged so far to the file and stops the logger keeping a copy of every
			// line in memory, which it does until set_init (desktop RPCS3 calls it in main). Without
			// it the app's memory grew by every log line ever written: 1.3 -> 4.2 GB in 2 minutes of
			// a TTY-heavy test program until the app was killed, and slowly in every game.
			logs::set_init({});
			sys_log.always()("UWP: %s", storage_note);
			sys_log.always()("UWP: %s", place_hdd());

			// Any fatal log line (e.g. a dying RSX thread, which doesn't stop the emulator) turns the screen red.
			// Except the patch engine's (PAT): it logs a broken user patch.yml as fatal, skips that file and the
			// game runs on. Seen on .75-.77: an undefined YAML anchor covered the running XMB and every game with
			// the error screen and was reported as a crash at each start.
			struct fatal_listener final : logs::listener
			{
				void log(u64, const logs::message& msg, std::string_view prefix, std::string_view text) override
				{
					if (logs::level{msg} == logs::level::fatal && !(msg->name && std::string_view{msg->name} == "PAT"))
					{
						{
							std::lock_guard lock(g_frame_mutex);
							if (g_fatal_text.empty())
								g_fatal_text = fmt::format("%s%s", prefix, text.substr(0, 600));
						}
						g_state = shell_state::failed;
						uwp_telemetry::on_fatal(fmt::format("%s%s", prefix, text.substr(0, 600)));
					}
				}
			};
			static fatal_listener s_fatal_listener;
			logs::listener::add(&s_fatal_listener);

			// Mesa's own messages (shader compiler, D3D12 failures) go to stderr; keep them in LocalState.
			if (FILE* f = std::freopen((g_local_dir + "mesa.log").c_str(), "w", stderr))
				std::setvbuf(f, nullptr, _IONBF, 0);
			_putenv_s("MESA_LOG_LEVEL", "info");
			// D3D12 debug layer for Dozen only on request (LocalState/d3d12_debug). On the Xbox it is
			// only partly present and runs since it was enabled by default (builds 12-18) hit heap corruption.
			if (fs::is_file(g_local_dir + "d3d12_debug"))
				_putenv_s("DZN_DEBUG", "d3d12");
			// VK_EXT_external_memory_host (D3D12 heaps opened on PS3 memory) only on request
			// (LocalState/ext_host_mem) while it is a suspect for the startup heap corruption.
			if (fs::is_file(g_local_dir + "ext_host_mem"))
				_putenv_s("DZN_EXT_HOST_MEM", "1");
			// Dozen reuses command buffers' internal D3D12 buffers; LocalState/no_dzn_bufpool turns that off (A/B).
			if (fs::is_file(g_local_dir + "no_dzn_bufpool"))
				_putenv_s("DZN_NO_BUFPOOL", "1");
			// Replays each self-contained D3D12 call on a scratch list to name the one that breaks a command list
			// (Close E_INVALIDARG, shown as VK_ERROR_OUT_OF_HOST_MEMORY). Slow; LocalState/dzn_probe for one repro.
			if (fs::is_file(g_local_dir + "dzn_probe"))
				_putenv_s("DZN_PROBE", "0");

			// Errors and warnings from the Vulkan driver (Mesa Dozen), with Mesa's source file:line.
			uwp_vkshim_log = [](const char* where, const char* text)
			{
				vk_drv_log.error("%s: %s", where, text);
			};

			sys_log.always()("RPCS3 UWP shell starting");
			sys_log.always()("%s", utils::get_system_info());
			log_app_memory("startup");
			{
				// Desktop functions LLVM imports are bound at runtime (uwp_lazyimports.c); list the missing ones.
				char missing[2048];
				uwp_lazy_report(missing, sizeof(missing));
				sys_log.always()("UWP: system functions missing on this device (calls fail): %s", missing[0] ? missing : "none");
			}

			thread_ctrl::set_native_priority(0);
			g_main_thread_id = GetCurrentThreadId();
			create_callbacks();

			Emu.SetSupportedRenderers({video_renderer::null, video_renderer::vulkan});
			Emu.SetHasGui(false);
			Emu.SetHeadless(false); // headless mode would force the null renderer
			Emu.SetUsr("00000001");
			Emu.Init();

			// Always Vulkan through Mesa's Dozen (D3D12). Emu.Init's default renderer is Null, so a fresh
			// config.yml says Null; it must not be taken as a choice. An empty LocalState/null_renderer
			// file forces the null renderer for CPU-only tests.
			const bool use_null = fs::is_file(g_local_dir + "null_renderer");
			g_cfg.video.renderer.set(use_null ? video_renderer::null : video_renderer::vulkan);
			sys_log.always()("UWP: renderer: %s", g_cfg.video.renderer.get());
			// XAudio2 sound; an empty LocalState/null_audio file turns it off.
			const bool null_audio = fs::is_file(g_local_dir + "null_audio");
			g_cfg.audio.renderer.set(null_audio ? audio_renderer::null : audio_renderer::xaudio);
			sys_log.always()("UWP: audio: %s", null_audio ? "null" : "XAudio2");
			// Controllers 1-4 as PS3 pads 1-4 (written once; the XMB and games read it at boot).
			uwp_input_default_config();
			uwp_input_load_script(g_local_dir + "autopress");
			g_cfg.audio.music.set(music_handler::null);
			g_cfg.io.camera.set(camera_handler::null);

			// PPU and SPU on the LLVM recompilers when LLVM is linked, else the interpreters. SPU LLVM
			// nearly doubled GTA V's frame rate over ASMJIT (5.7 -> 10-11 fps) once its cache was warm.
			// Empty files in LocalState switch decoders for tests: ppu_interpreter, spu_interpreter,
			// spu_asmjit, or interpreter (both interpreters).
			const bool all_interp = fs::is_file(g_local_dir + "interpreter");
			const bool spu_interp = all_interp || fs::is_file(g_local_dir + "spu_interpreter");
#ifdef LLVM_AVAILABLE
			const bool ppu_llvm = !all_interp && !fs::is_file(g_local_dir + "ppu_interpreter");
			const bool spu_llvm = !spu_interp && !fs::is_file(g_local_dir + "spu_asmjit");
#else
			const bool ppu_llvm = false, spu_llvm = false;
#endif
			g_cfg.core.ppu_decoder.set(ppu_llvm ? ppu_decoder_type::llvm : ppu_decoder_type::_static);
			g_cfg.core.spu_decoder.set(spu_interp ? spu_decoder_type::_static : spu_llvm ? spu_decoder_type::llvm : spu_decoder_type::asmjit);
			// 8 LLVM threads peaked at 4.4 of the 5 GB while the XMB compiled; use 6 unless set.
			if (g_cfg.core.llvm_threads == 0)
				g_cfg.core.llvm_threads.set(6);
			sys_log.always()("UWP: PPU decoder: %s, SPU decoder: %s, LLVM threads: %u",
				g_cfg.core.ppu_decoder.get(), g_cfg.core.spu_decoder.get(), g_cfg.core.llvm_threads.get());
			// PPU/SPU compile jobs wait while less than this is left of the app's memory (MB, default 1280).
			rpcs3::utils::g_uwp_app_memory = [](u64* limit) -> u64 { return get_app_memory_usage(reinterpret_cast<UINT64*>(limit)); };
			if (fs::file f{g_local_dir + "compile_headroom"})
			{
				const u32 v = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
				if (v <= 4096)
					rpcs3::utils::uwp_compile_gate::headroom_mb = v;
			}
			if (fs::file f{g_local_dir + "compile_job_mb"})
			{
				const u32 v = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
				if (v <= 4096)
					rpcs3::utils::uwp_compile_gate::job_mb = v;
			}
			sys_log.always()("UWP: compile memory headroom: %u MB + %u MB per running job", rpcs3::utils::uwp_compile_gate::headroom_mb, rpcs3::utils::uwp_compile_gate::job_mb);
			// SPU LLVM background compile workers (RPCS3 picks 2 for 8 threads). LocalState/spu_workers
			// holds another count (1-8); 0 gives RPCS3's.
			if (fs::file f{g_local_dir + "spu_workers"})
			{
				g_uwp_spu_llvm_workers = std::min<u32>(static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10)), 8);
			}
			sys_log.always()("UWP: SPU LLVM background compile workers: %s", g_uwp_spu_llvm_workers ? std::to_string(g_uwp_spu_llvm_workers) : std::string("RPCS3 default"));
			// Desktop RPCS3 raises the system timer resolution (rpcs3.cpp); without it every short
			// sleep and timeout of the emulated threads lasts a whole timer tick. Measured below
			// before and after. An empty LocalState/default_timer file leaves it alone.
			{
				const auto measure_us = []()
				{
					const u64 start = get_system_time();
					for (int i = 0; i < 20; i++)
						::Sleep(1);
					return (get_system_time() - start) / 20.;
				};
				using query_fn = LONG(NTAPI*)(PULONG, PULONG, PULONG);
				using set_fn = LONG(NTAPI*)(ULONG, BOOLEAN, PULONG);
				const auto query = reinterpret_cast<query_fn>(uwp_lazy_lookup(L"ntdll.dll", "NtQueryTimerResolution"));
				const auto set = reinterpret_cast<set_fn>(uwp_lazy_lookup(L"ntdll.dll", "NtSetTimerResolution"));
				ULONG min_res = 0, max_res = 0, cur_res = 0, new_res = 0;
				const bool queried = query && query(&min_res, &max_res, &cur_res) == 0;
				const f64 before = measure_us();
				const bool raised = queried && set && !fs::is_file(g_local_dir + "default_timer") && set(max_res, TRUE, &new_res) == 0;
				sys_log.always()("UWP: timer resolution %.2f ms (range %.2f-%.2f ms)%s; Sleep(1) took %.0f us before, %.0f us after",
					cur_res / 10000., max_res / 10000., min_res / 10000., raised ? fmt::format(", raised to %.2f ms", new_res / 10000.) : std::string(queried ? ", left as is" : ", query unavailable"),
					before, raised ? measure_us() : before);
			}
			// RSX thread sleeps instead of spinning while the game gives it nothing to do (us per check,
			// default 200 in RSXFIFO.cpp; "0" spins as RPCS3 does).
			if (fs::file f{g_local_dir + "rsx_idle_sleep"})
			{
				const u32 v = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
				rsx::g_uwp_rsx_idle_sleep_us = std::min<u32>(v, 2000);
			}
			sys_log.always()("UWP: RSX idle sleep: %u us", rsx::g_uwp_rsx_idle_sleep_us);
			// The FIFO cache line holding PUT is copied without the atomic re-read (RSXFIFO.cpp).
			rsx::g_uwp_fifo_partial_line = !fs::is_file(g_local_dir + "fifo_partial_line_atomic");
			sys_log.always()("UWP: FIFO line at PUT: %s", rsx::g_uwp_fifo_partial_line ? "plain copy" : "atomic re-read");
			rsx::g_uwp_fifo_retry_cap = !fs::is_file(g_local_dir + "fifo_no_retry_cap");
			sys_log.always()("UWP: FIFO busy lines: %s", rsx::g_uwp_fifo_retry_cap ? "plain copy after 50 us" : "re-read until stable");
			if (fs::file f{g_local_dir + "usleep_spin"})
			{
				const u64 v = std::strtoull(f.to_string().c_str(), nullptr, 10);
				g_uwp_usleep_spin_us = std::clamp<u64>(v, 1, 5000);
			}
			sys_log.always()("UWP: usleep spin: last %u us", g_uwp_usleep_spin_us);
			// Off by default: on .51 CreatePipelineLibrary removed the D3D12 device on the Xbox.
			g_uwp_pso_library = fs::is_file(g_local_dir + "pso_library") && !fs::is_file(g_local_dir + "no_pso_library");
			sys_log.always()("UWP: D3D12 PSO library: %s", g_uwp_pso_library ? "on" : "off");
			g_mem_watch = !fs::is_file(g_local_dir + "no_mem_watch");
			sys_log.always()("UWP: app memory poll every second: %s", g_mem_watch ? "on" : "off");
			g_uwp_um_wait = fs::is_file(g_local_dir + "um_wait");
			sys_log.always()("UWP: CPU waitx %d, waitpkg %d; short sleeps %s", +utils::has_waitx(), +utils::has_waitpkg(),
				g_uwp_um_wait && utils::has_um_wait() ? "pause the core (um_wait)" : utils::has_appropriate_um_wait() ? "pause the core" : "yield");
			g_uwp_config_override_path = g_local_dir + "config_override.yml";
			// Stencil masks and depth bias are baked into the Vulkan pipelines so Dozen builds their
			// D3D12 PSOs in the background, not at the draw (hiccups in Portal 2). An empty
			// LocalState/dynamic_stencil_bias file brings back RPCS3's dynamic state.
			g_uwp_static_pipeline_state = !fs::is_file(g_local_dir + "dynamic_stencil_bias");
			sys_log.always()("UWP: stencil masks and depth bias as %s state", g_uwp_static_pipeline_state ? "pipeline" : "dynamic");
			// New shaders' SPIR-V compile on the pipeline compiler threads, not the RSX thread
			// (VKProgramPipeline.cpp). An empty LocalState/sync_shader_compile file keeps it on RSX.
			g_uwp_deferred_shader_compile = !fs::is_file(g_local_dir + "sync_shader_compile");
			sys_log.always()("UWP: shader SPIR-V compile on %s", g_uwp_deferred_shader_compile ? "the pipeline compiler threads" : "the RSX thread");
			// Each frame's 8 MB copy to the shell runs on a thread of its own, not the RSX thread
			// (swapchain_uwp.hpp). An empty LocalState/sync_present_copy file keeps it on RSX.
			vk::g_uwp_async_present_copy = !fs::is_file(g_local_dir + "sync_present_copy");
			sys_log.always()("UWP: frame copy to the shell on %s", vk::g_uwp_async_present_copy ? "its own thread" : "the RSX thread");
			// LLVM precompilation compiles every module in dev_flash (~580) before the XMB starts:
			// 36+ minutes on the first boot on the Xbox. Without it only the modules that load get
			// compiled (the rest when first used). An empty LocalState/precompile file turns it on.
			g_cfg.core.llvm_precompilation.set(fs::is_file(g_local_dir + "precompile"));
			// Measured on the Xbox XMB: Mega SPU blocks are safe and marginally faster.
			g_cfg.core.spu_block_size.set(spu_block_size_type::mega);
			// The shader interpreter costs ~1.5 GB of the 5 GB and ~20 s of XMB load on the Xbox,
			// with no fps gain; Relaxed ZCULL Sync breaks RSX pipelines on Dozen.
			g_cfg.video.shadermode.set(shader_mode::async_recompiler);
			g_cfg.video.relaxed_zcull_sync.set(false);
			// Dozen reports 4 GB of video memory, but on the Xbox it comes out of the app's 5 GB, so
			// the texture and surface caches only start evicting long after the app is out of memory
			// (Watch Dogs). Cap it; LocalState/vram_limit holds another size in MB (256-65536).
			{
				u32 vram_mb = 1536;
				if (fs::file f{g_local_dir + "vram_limit"})
				{
					const std::string text = f.to_string();
					const u32 v = static_cast<u32>(std::strtoul(text.c_str(), nullptr, 10));
					if (v >= 256 && v <= 65536)
						vram_mb = v;
				}
				g_cfg.video.vk.vram_allocation_limit.set(vram_mb);
				sys_log.always()("UWP: VRAM allocation limit: %u MB", vram_mb);
			}
			// Largest descriptor subpool per shader program (RPCS3 default 4096 sets); test switch.
			if (fs::file f{g_local_dir + "desc_pool_max"})
			{
				const u32 v = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
				if (v >= 16 && v <= 4096)
					g_uwp_desc_pool_max = v;
				sys_log.always()("UWP: descriptor pool max sets: %u", g_uwp_desc_pool_max);
			}
			// Live graphics pipelines kept before idle ones are evicted (0 = keep all, as upstream).
			if (fs::file f{g_local_dir + "pipeline_limit"})
			{
				g_uwp_pipeline_limit = static_cast<u32>(std::strtoul(f.to_string().c_str(), nullptr, 10));
			}
			sys_log.always()("UWP: pipeline limit: %u", g_uwp_pipeline_limit);
			// PS3 networking: RPCS3 ships with the network "Disconnected"; turn it on once so the XMB
			// and games see an internet connection (the menu's Network setting can switch it off again,
			// which then sticks). PSN stays off until an RPCN login succeeds (Settings > RPCN account).
			if (!fs::is_file(g_local_dir + "net_default_set"))
			{
				g_cfg.net.net_active.set(np_internet_status::enabled);
				fs::write_file(g_local_dir + "net_default_set", fs::rewrite, std::string_view("1"));
			}
			// An empty LocalState/no_network file forces it off for test runs (back on once removed).
			if (fs::is_file(g_local_dir + "no_network"))
			{
				g_cfg.net.net_active.set(np_internet_status::disabled);
				fs::write_file(g_local_dir + "net_forced_off", fs::rewrite, std::string_view("1"));
			}
			else if (fs::is_file(g_local_dir + "net_forced_off"))
			{
				g_cfg.net.net_active.set(np_internet_status::enabled);
				fs::remove_file(g_local_dir + "net_forced_off");
			}
			sys_log.always()("UWP: network: %s, PSN: %s", g_cfg.net.net_active.get(), g_cfg.net.psn_status.get());

			// Stats overlay (menu Settings toggle, off by default): top right, PS3 firmware font sized
			// for a TV. Full detail (FPS, CPU, GPU) is the default once; the menu can change it.
			g_cfg.video.perf_overlay.position.set(screen_quadrant::top_right);
			g_cfg.video.perf_overlay.font_size.set(14);
			g_cfg.video.perf_overlay.margin_x.set(3);
			g_cfg.video.perf_overlay.margin_y.set(4);
			g_cfg.video.perf_overlay.opacity.set(90); // the XMB clock under it showed through at 70
			if (!fs::is_file(g_local_dir + "stats_overlay_defaults"))
			{
				g_cfg.video.perf_overlay.level.set(detail_level::high);
				fs::write_file(g_local_dir + "stats_overlay_defaults", fs::rewrite, std::string_view{"1"});
			}

			// An early PPU test wrote dev_hdd0/game/TEST12345 without a PARAM.SFO, which the
			// XMB lists as "Corrupted Data"; Device Portal cannot delete folders, so drop it here.
			const std::string stray_game = g_cfg_vfs.get(g_cfg_vfs.dev_hdd0) + "game/TEST12345";
			if (fs::is_dir(stray_game) && !fs::is_file(stray_game + "/PARAM.SFO"))
				sys_log.always()("UWP: removing stray %s: %s", stray_game, fs::remove_all(stray_game));

			Emulator::SaveSettings(g_cfg.to_string(), {});

			// Opt-in log uploads (asked on the first start); reports a previous run that ended during a game.
			uwp_telemetry::init(g_local_dir);

			uwp_frontend::init({g_local_dir, get_package_dir(), [](std::function<void()> func)
			{
				g_emu_callbacks.call_from_main_thread(std::move(func), nullptr);
			}, g_no_storage});

			// The app opens its controller menu; the XMB is started from the Games tab. A
			// LocalState/autoboot file (used by the remote test runs) boots straight away instead:
			// the XMB if it contains "xmb", an installed game if it holds a title ID (BLUS12345),
			// a game folder or .iso if it holds a path, otherwise the first program in LocalState/boot/.
			// A launch link that started the app (serve_launch_link) boots on the loop's first tick.
			if (start_autotest())
			{
				// A batch test run (LocalState/autotest) boots its programs itself.
			}
			else if (fs::is_file(g_local_dir + "autoboot"))
			{
				fs::file f(g_local_dir + "autoboot");
				const std::string what = f ? fmt::trim(f.to_string(), " \t\r\n") : std::string();
				std::string target = resolve_boot_target(what);
				if (target.empty())
					target = find_boot_target();
				if (!uwp_frontend::boot(target))
					g_state = shell_state::failed;
			}

			// Serve main-thread requests for as long as the app lives (shutdown needs them too).
			bool logged_end = false;
			for (u32 ticks = 1;; ticks++)
			{
				run_main_thread_queue();
				Sleep(10);
				run_autotest();
				serve_launch_link();

				if (g_state == shell_state::booting || g_state == shell_state::running)
				{
					watch_app_memory(ticks);
					start_background_precompile(ticks);
					report_stall(ticks);
				}
				else if (!logged_end && Emu.IsStopped(true))
				{
					log_app_memory("end");
					logged_end = true;
				}
			}
		}

		log_app_memory("end");
		return 0;
	}

	// Batch test runs for stress tests and benchmarks. LocalState/autotest names a folder of PS3
	// programs (.elf/.self; SPU images .spu.elf are skipped), or holds "bench" for the ones the
	// package ships in test/stress/ (uwp/bench and ps3autotests). They boot one
	// after another; each runs until it exits or for at most 300 s (or the seconds on the file's
	// second line). Their TTY output (and an output.txt they write next to themselves) and run time
	// go to LocalState/autotest_results.txt. The file is renamed to autotest.done before the first
	// boot, so a batch that is cut off never starts again when the app is next opened.
	struct autotest_batch
	{
		std::vector<std::string> programs;
		usz next = 0;
		bool running = false;
		bool timed_out = false;
		u32 limit_s = 300;
		u64 tty_start = 0;
		std::chrono::steady_clock::time_point started;
		std::chrono::steady_clock::time_point batch_started;
	};

	autotest_batch* g_autotest = nullptr;

	void autotest_write(const std::string& text)
	{
		fs::file f(g_local_dir + "autotest_results.txt", fs::write + fs::create + fs::append);
		if (f)
			f.write(text);
	}

	bool start_autotest()
	{
		if (!fs::is_file(g_local_dir + "autotest"))
			return false;

		const std::string spec = fs::file(g_local_dir + "autotest").to_string();
		fs::rename(g_local_dir + "autotest", g_local_dir + "autotest.done", true);

		const auto lines = fmt::split(spec, {"\n", "\r"});
		std::string what = lines.empty() ? std::string() : fmt::trim(lines[0], " \t");
		auto batch = std::make_unique<autotest_batch>();
		if (lines.size() > 1)
			batch->limit_s = std::clamp<u32>(static_cast<u32>(std::strtoul(lines[1].c_str(), nullptr, 10)), 5, 3600);

		// Lines after the second are a config override (YAML, as in config.yml) for every program,
		// e.g. "Core:" and "  Preferred SPU Threads: 4": written as <program>.yml, RPCS3's custom
		// config next to an ELF. A/B runs of a setting need no app change.
		std::string config;
		for (usz i = 0, nl = 0; i < spec.size(); i++)
		{
			if (spec[i] == '\n' && ++nl == 2)
			{
				config = spec.substr(i + 1);
				break;
			}
		}
		if (config.find_first_not_of(" \t\r\n") == umax)
			config.clear();

		// "benchonly": only bench.elf (quick A/B runs).
		std::string dir = what == "bench" || what == "benchonly" || what.empty() ? get_package_dir() + "test/stress/" : what;
		if (!dir.ends_with('/') && !dir.ends_with('\\'))
			dir += '/';

		// The package is read-only and some tests write output.txt next to themselves: run copies.
		if (dir.starts_with(get_package_dir()))
		{
			const std::string copy = g_local_dir + "autotest_programs/";
			fs::remove_all(copy, false);
			std::vector<std::string> sub{""};
			for (usz i = 0; i < sub.size(); i++)
			{
				fs::create_path(copy + sub[i]);
				for (const auto& entry : fs::dir(dir + sub[i]))
				{
					if (entry.name == "." || entry.name == "..")
						continue;
					if (entry.is_directory)
						sub.push_back(sub[i] + entry.name + '/');
					else
						fs::copy_file(dir + sub[i] + entry.name, copy + sub[i] + entry.name, true);
				}
			}
			dir = copy;
		}

		// Folders are walked one level deep (ps3autotests keeps one test per folder).
		std::vector<std::string> dirs{dir};
		for (usz i = 0; i < dirs.size(); i++)
		{
			for (const auto& entry : fs::dir(dirs[i]))
			{
				if (entry.name == "." || entry.name == "..")
					continue;
				if (entry.is_directory)
				{
					if (i == 0)
						dirs.push_back(dirs[i] + entry.name + '/');
				}
				else if ((entry.name.ends_with(".elf") || entry.name.ends_with(".self")) && !entry.name.ends_with(".spu.elf"))
				{
					batch->programs.push_back(dirs[i] + entry.name);
				}
			}
		}
		std::sort(batch->programs.begin(), batch->programs.end());
		if (what == "benchonly")
			std::erase_if(batch->programs, [](const std::string& p) { return !p.ends_with("/bench.elf"); });
		for (const auto& prog : batch->programs)
		{
			if (!config.empty())
				fs::write_file(prog + ".yml", fs::rewrite, config);
			else if (prog.starts_with(g_local_dir))
				fs::remove_file(prog + ".yml");
		}

		fs::remove_file(g_local_dir + "autotest_results.txt");
		autotest_write(fmt::format("AUTOTEST %s: %u programs, %u s limit each, PPU %s, SPU %s, usleep spin %u us\n", dir, batch->programs.size(), batch->limit_s,
			g_cfg.core.ppu_decoder.get(), g_cfg.core.spu_decoder.get(), g_uwp_usleep_spin_us));
		if (!config.empty())
			autotest_write(fmt::format("CONFIG\n%s%sEND CONFIG\n", config, config.ends_with('\n') ? "" : "\n"));
		sys_log.always()("UWP autotest: %u programs from %s", batch->programs.size(), dir);
		batch->batch_started = std::chrono::steady_clock::now();
		g_autotest = batch.release();
		return true;
	}

	void run_autotest()
	{
		autotest_batch* b = g_autotest;
		if (!b)
			return;

		const auto now = std::chrono::steady_clock::now();
		const std::string tty_path = fs::get_log_dir() + "TTY.log";

		if (b->running)
		{
			if (!Emu.IsStopped(true))
			{
				if (!b->timed_out && now - b->started > std::chrono::seconds(b->limit_s))
				{
					b->timed_out = true;
					sys_log.always()("UWP autotest: time limit reached, stopping");
					Emu.GracefulShutdown(false, true);
				}
				return;
			}

			const std::string& path = b->programs[b->next];
			const double secs = std::chrono::duration<double>(now - b->started).count();
			logs::listener::sync_all();
			std::string out;
			if (fs::file tty{tty_path}; tty && tty.size() > b->tty_start)
			{
				out.resize(tty.size() - b->tty_start);
				out.resize(tty.read_at(b->tty_start, out.data(), out.size()));
			}
			const std::string output_txt = path.substr(0, path.find_last_of("/\\") + 1) + "output.txt";
			if (fs::file f{output_txt})
			{
				out += "--- output.txt ---\n" + f.to_string();
				f.close();
				fs::remove_file(output_txt);
			}
			if (!out.empty() && !out.ends_with('\n'))
				out += '\n';
			const char* how = b->timed_out ? "timeout" : g_state == shell_state::failed ? "failed" : "ok";
			autotest_write(fmt::format("%sEND %s %s %.3fs\n", out, path, how, secs));
			sys_log.always()("UWP autotest: %s %s after %.3fs", path, how, secs);
			b->running = false;
			b->next++;
			return;
		}

		if (b->next >= b->programs.size())
		{
			const double secs = std::chrono::duration<double>(now - b->batch_started).count();
			autotest_write(fmt::format("AUTOTEST done in %.1fs\n", secs));
			sys_log.always()("UWP autotest: done");
			g_autotest = nullptr;
			delete b;
			return;
		}

		if (!Emu.IsStopped(true))
			return;

		const std::string& path = b->programs[b->next];
		b->tty_start = fs::file(tty_path).size();
		b->timed_out = false;
		b->started = now;
		autotest_write(fmt::format("RUN %s\n", path));
		g_state = shell_state::booting;
		if (!uwp_frontend::boot(path))
		{
			autotest_write(fmt::format("END %s boot-failed 0s\n", path));
			b->next++;
			return;
		}
		b->running = true;
	}

	// With LLVM precompilation off, XMB modules compile the first time they load: the XMB freezes for
	// 2-12 s per plugin (telemetry, 0.1.35.0: up to 5 min of frozen XMB in a first session after an
	// update). Once the XMB has drawn frames for 30 s, compile the rest of dev_flash in the background
	// at low priority (cached modules are skipped), so later visits hit the cache. One worker on one
	// JIT core. The XMB's plugins go first, then the libraries it loads. A finished run is remembered
	// in LocalState/background_compile_done (app version, firmware, cache folder), so it runs once per
	// update. LocalState/no_background_compile turns it off (0.1.31.4's version with every core
	// starved the XMB; this one has been one worker since 0.1.32.1).
	void start_background_precompile(u32 ticks)
	{
		static u32 since = 0;
		static u64 serial0 = 0;
		static bool started = false;

		if (Emu.IsStopped(true))
		{
			since = 0;
			started = false;
			return;
		}

		if (started || g_state != shell_state::running || !Emu.IsVsh() || g_cfg.core.ppu_decoder != ppu_decoder_type::llvm || g_cfg.core.llvm_precompilation)
			return;

		u64 serial;
		{
			std::lock_guard lock(g_frame_mutex);
			serial = g_frame_serial;
		}

		if (!since)
		{
			since = ticks;
			serial0 = serial;
			return;
		}

		if (ticks - since < 3000 || serial == serial0)
			return;

		started = true;
		if (fs::is_file(g_local_dir + "no_background_compile"))
			return;

		const std::string done_path = g_local_dir + "background_compile_done";
		std::string stamp = fmt::format("%s|%s|%s", RPCS3_XBOX_VERSION, utils::get_firmware_version(), fs::get_cache_dir());
		if (fs::file f{done_path}; f && f.to_string() == stamp)
			return;

		sys_log.always()("UWP: compiling the remaining dev_flash PPU modules in the background");
		g_fxo->init<named_thread>("PPU Background Compiler"sv, [done_path, stamp = std::move(stamp)]()
		{
			thread_ctrl::scoped_priority low_prio(-1);
			// Libraries only: precompiling executables swaps out the running XMB's main module.
			g_ppu_precompile_prx_only = true;
			const u64 start = get_system_time();
			for (const char* dir : {"/dev_flash/vsh/module/", "/dev_flash/sys/internal/", "/dev_flash/sys/external/"})
			{
				if (Emu.IsStopped())
					break;
				std::vector<std::string> dirs{vfs::get(dir)};
				const u64 dir_start = get_system_time();
				ppu_precompile(dirs, nullptr, false);
				sys_log.notice("UWP: background PPU compile of %s took %us", dir, (get_system_time() - dir_start) / 1'000'000);
			}
			const bool stopped = Emu.IsStopped();
			if (!stopped)
				fs::write_file(done_path, fs::rewrite, stamp);
			sys_log.always()("UWP: background PPU compile %s after %us", stopped ? "stopped" : "finished", (get_system_time() - start) / 1'000'000);
		});
	}

	// Startup stall diagnosis: while emulation runs and no new frame arrived for a second, log
	// once a second (up to 20 times per stall) where each PPU thread is.
	void report_stall(u32 ticks)
	{
		static u64 last_serial = 0;
		static u32 last_change = 0;
		static u32 reports = 0;

		if (Emu.IsStopped(true) || !Emu.IsRunning())
		{
			last_change = ticks;
			reports = 0;
			return;
		}

		u64 serial;
		{
			std::lock_guard lock(g_frame_mutex);
			serial = g_frame_serial;
		}

		if (serial != last_serial || !last_change)
		{
			if (reports)
				sys_log.always()("UWP stall: frames resumed after %.2fs", (ticks - last_change) / 100.0);
			last_serial = serial;
			last_change = ticks;
			reports = 0;
			return;
		}

		const u32 idle = ticks - last_change;
		if (idle < 100 || idle % 100 != 0 || reports >= 20)
			return;

		reports++;
		std::string out = fmt::format("UWP stall: no new frame for %.0fs (frame %u):", idle / 100.0, serial);
		idm::select<named_thread<ppu_thread>>([&](u32, ppu_thread& ppu)
		{
			const char* func = ppu.current_function;
			fmt::append(out, "\n  %s: cia=0x%x state=%s func=%s last=%s", ppu.get_name(), ppu.cia, +ppu.state,
				func ? func : "-", ppu.last_function ? ppu.last_function : "-");
		});
		idm::select<named_thread<spu_thread>>([&](u32, spu_thread& spu)
		{
			fmt::append(out, "\n  %s: pc=0x%x state=%s", spu.get_name(), spu.pc, +spu.state);
		});
		if (const auto render = rsx::get_current_renderer(); render && render->ctrl)
		{
			fmt::append(out, "\n  RSX: get=0x%x put=0x%x last semaphore 0x%x (cmd at 0x%x)", +render->ctrl->get, +render->ctrl->put,
				render->last_sema_addr, render->last_sema_cmd);
		}
		sys_log.always()("%s", out);
	}

	// The newest frame from the emulator, uploaded into a texture of the shell's device; shared by the
	// XAML shell's render thread and the software-drawn menu's loop.
	struct game_frame
	{
		bool have_frame = false;
		bool frame_live = false; // a frame counts as live until it has gone a second without changing
		ID3D11Texture2D* texture = nullptr;
	};

	game_frame update_game_frame(ID3D11Device* dev, ID3D11DeviceContext* ctx, shell_state st, bool new_game = false)
	{
		static u64 shown_serial = 0;
		static ID3D11Texture2D* frame_tex = nullptr;
		static std::vector<u8> shown_pixels;
		bool have_frame = false, upload = false;
		if (st == shell_state::running || st == shell_state::booting)
		{
			std::lock_guard lock(g_frame_mutex);
			if (new_game)
			{
				// A new game: the last picture of the previous one must not show.
				g_frame_serial = 0;
				shown_serial = 0;
			}
			if (g_frame_serial && g_frame_width == c_display_width && g_frame_height == c_display_height)
			{
				if (!frame_tex)
				{
					D3D11_TEXTURE2D_DESC td{};
					td.Width = c_display_width;
					td.Height = c_display_height;
					td.MipLevels = 1;
					td.ArraySize = 1;
					td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
					td.SampleDesc.Count = 1;
					td.Usage = D3D11_USAGE_DEFAULT;
					dev->CreateTexture2D(&td, nullptr, &frame_tex);
				}
				if (frame_tex && shown_serial != g_frame_serial)
				{
					g_frame_pixels.swap(shown_pixels);
					shown_serial = g_frame_serial;
					upload = true;
				}
				have_frame = frame_tex != nullptr;
			}
		}
		if (upload)
			ctx->UpdateSubresource(frame_tex, 0, nullptr, shown_pixels.data(), c_display_width * 4, 0);

		static auto last_new_frame = std::chrono::steady_clock::now();
		if (upload)
			last_new_frame = std::chrono::steady_clock::now();
		return {have_frame, have_frame && std::chrono::steady_clock::now() - last_new_frame < std::chrono::seconds(1), frame_tex};
	}

	// While a game boots without a frame (first boots compile PPU code for minutes), or while
	// PPU/SPU code compiles and the last frame has stopped changing, show a loading screen with
	// the compile progress instead of a plain color or a frozen picture.
	bool show_loading_screen(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv, shell_state st, bool have_frame, bool frame_live)
	{
		if (st != shell_state::booting && st != shell_state::running)
			return false;

		static bool showing = false;
		static auto since = std::chrono::steady_clock::now();
		static auto last_shown = std::chrono::steady_clock::now();
		static u32 tick = 0;

		// The module/file counters belong to the compile in progress; the progress text can
		// still hold an older message (e.g. the shader cache's "pipeline object N of N").
		const u32 total = g_progr_ptotal, done = g_progr_pdone;
		const u32 ftotal = g_progr_ftotal, fdone = g_progr_fdone;
		const bool compiling = (total && done < total) || (ftotal && fdone < ftotal);
		const std::string text = compiling ? std::string() : std::string(g_progr_text);

		// Over a picture, only when a compile has run 1.5 s (short on-demand compiles don't flash it).
		static bool was_compiling = false;
		static auto compile_since = std::chrono::steady_clock::now();
		if (compiling && !was_compiling)
			compile_since = std::chrono::steady_clock::now();
		was_compiling = compiling;
		const bool long_compile = compiling && std::chrono::steady_clock::now() - compile_since >= std::chrono::milliseconds(1500);

		if (frame_live || (have_frame && !long_compile) || (!compiling && (text.empty() || st == shell_state::running)))
		{
			showing = false;
			return false;
		}
		// The elapsed time covers the whole compile: a compile runs file by file and stage by
		// stage, with short gaps between them, so only restart it after 10 s without a screen.
		const auto now = std::chrono::steady_clock::now();
		if (!showing)
		{
			showing = true;
			if (now - last_shown > std::chrono::seconds(10))
				since = now;
			tick = 0;
		}
		last_shown = now;

		static ID3D11Texture2D* tex = nullptr;
		if (!tex)
		{
			D3D11_TEXTURE2D_DESC td{};
			td.Width = uwp_frontend::canvas_width;
			td.Height = uwp_frontend::canvas_height;
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)))
				return false;
		}

		// Redraw a few times a second; the text and counters change slowly.
		if (tick++ % 15 == 0)
		{
			const u64 secs = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - since).count();
			std::string title = text, detail;
			if (compiling)
			{
				title = "Compiling PPU code";
				if (ftotal)
					fmt::append(detail, "File %u of %u", fdone, ftotal);
				if (total)
					fmt::append(detail, "%sModule %u of %u", ftotal ? ", " : "", done, total);
				detail += ". ";
			}
			fmt::append(detail, "%u:%02u elapsed.\n\nThe first start of a game or the system menu compiles its code for this console. "
				"Later starts reuse it.", secs / 60, secs % 60);
			const u32* pixels = nullptr;
			if (!uwp_frontend::loading_frame(title, detail, done, total, pixels))
				return false;
			ctx->UpdateSubresource(tex, 0, nullptr, pixels, uwp_frontend::canvas_width * 4, 0);
		}

		ID3D11Resource* target = nullptr;
		rtv->GetResource(&target);
		ctx->CopyResource(target, tex);
		target->Release();
		return true;
	}

	// The red error screen with the fatal log line that caused it, so a crash can be reported
	// without the log. False (plain red) when there is no text or the menu isn't ready.
	bool show_error_screen(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11RenderTargetView* rtv)
	{
		static ID3D11Texture2D* tex = nullptr;
		static std::string shown;
		std::string text;
		{
			std::lock_guard lock(g_frame_mutex);
			text = g_fatal_text;
		}
		if (text.empty())
			return false;
		if (!tex)
		{
			D3D11_TEXTURE2D_DESC td{};
			td.Width = uwp_frontend::canvas_width;
			td.Height = uwp_frontend::canvas_height;
			td.MipLevels = 1;
			td.ArraySize = 1;
			td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
			td.SampleDesc.Count = 1;
			td.Usage = D3D11_USAGE_DEFAULT;
			if (FAILED(dev->CreateTexture2D(&td, nullptr, &tex)))
				return false;
		}
		if (shown != text)
		{
			const u32* pixels = nullptr;
			if (!uwp_frontend::loading_frame("Emulation error", text + "\n\nThe full log is LocalState/rpcs3/RPCS3.log (RPCS3.prev.log after the app restarts).", 0, 0, pixels))
				return false;
			ctx->UpdateSubresource(tex, 0, nullptr, pixels, uwp_frontend::canvas_width * 4, 0);
			shown = text;
		}
		ID3D11Resource* target = nullptr;
		rtv->GetResource(&target);
		ctx->CopyResource(target, tex);
		target->Release();
		return true;
	}

	template <typename I>
	struct inspectable_impl : I
	{
		LONG refs = 1;
		const GUID& iid;

		explicit inspectable_impl(const GUID& id) : iid(id) {}
		virtual ~inspectable_impl() = default;

		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
		{
			if (riid == __uuidof(IUnknown) || riid == __uuidof(IInspectable) || riid == iid)
			{
				*out = static_cast<I*>(this);
				this->AddRef();
				return S_OK;
			}
			*out = nullptr;
			return E_NOINTERFACE;
		}
		ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs); }
		ULONG STDMETHODCALLTYPE Release() override
		{
			const LONG r = InterlockedDecrement(&refs);
			if (!r)
				delete this;
			return r;
		}
		HRESULT STDMETHODCALLTYPE GetIids(ULONG* count, IID** iids) override
		{
			*count = 0;
			*iids = nullptr;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetRuntimeClassName(HSTRING* name) override
		{
			*name = nullptr;
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE GetTrustLevel(TrustLevel* level) override
		{
			*level = BaseTrust;
			return S_OK;
		}
	};

	struct view final : inspectable_impl<winrt_min::IFrameworkView>
	{
		winrt_min::ICoreWindow* window = nullptr;

		view() : inspectable_impl(winrt_min::IID_IFrameworkView) {}

		HRESULT STDMETHODCALLTYPE Initialize(IInspectable*) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE SetWindow(winrt_min::ICoreWindow* w) override
		{
			window = w;
			window->AddRef();
			return S_OK;
		}
		HRESULT STDMETHODCALLTYPE Load(HSTRING) override { return S_OK; }
		HRESULT STDMETHODCALLTYPE Uninitialize() override { return S_OK; }

		HRESULT STDMETHODCALLTYPE Run() override
		{
			window->Activate();
			uwp_input_attach_view();
			winrt_min::ICoreDispatcher* dispatcher = nullptr;
			window->get_Dispatcher(&dispatcher);

			// RPCS3 threads need large stacks; give the emulator its own thread.
			CloseHandle(CreateThread(nullptr, 16 * 1024 * 1024, emulator_thread, nullptr, 0, nullptr));

			ID3D11Device* dev = nullptr;
			ID3D11DeviceContext* ctx = nullptr;
			IDXGISwapChain1* sc = nullptr;
			ID3D11RenderTargetView* rtv = nullptr;
			const D3D_FEATURE_LEVEL fls[] = { D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
			D3D_FEATURE_LEVEL got_fl{};
			const HRESULT hr_dev = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 4, D3D11_SDK_VERSION, &dev, &got_fl, &ctx);
			sys_log.notice("UWP: D3D11CreateDevice: 0x%08x, feature level 0x%x", static_cast<u32>(hr_dev), static_cast<u32>(got_fl));
			if (SUCCEEDED(hr_dev))
			{
				IDXGIDevice* dxdev = nullptr;
				IDXGIAdapter* adapter = nullptr;
				IDXGIFactory2* factory = nullptr;
				dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxdev));
				dxdev->GetAdapter(&adapter);
				adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
				DXGI_SWAP_CHAIN_DESC1 desc{};
				desc.Width = 1920;
				desc.Height = 1080;
				desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
				desc.SampleDesc.Count = 1;
				desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
				desc.BufferCount = 2;
				desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
				desc.Scaling = DXGI_SCALING_STRETCH;
				const HRESULT hr_sc = factory->CreateSwapChainForCoreWindow(dev, reinterpret_cast<IUnknown*>(window), &desc, nullptr, &sc);
				sys_log.notice("UWP: CreateSwapChainForCoreWindow: 0x%08x", static_cast<u32>(hr_sc));
				if (SUCCEEDED(hr_sc))
				{
					ID3D11Texture2D* backbuffer = nullptr;
					sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuffer));
					dev->CreateRenderTargetView(backbuffer, nullptr, &rtv);
					backbuffer->Release();
				}
				factory->Release();
				adapter->Release();
				dxdev->Release();
			}

			for (;;)
			{
				dispatcher->ProcessEvents(3 /* CoreProcessEventsOption::ProcessAllIfPresent: don't wait for input */);
				if (!sc || !rtv)
				{
					Sleep(100);
					continue;
				}

				// The menu, whenever no game is booting or running.
				const u32* menu_pixels = nullptr;
				bool menu_changed = false;
				if (uwp_frontend::frame(window, menu_pixels, menu_changed))
				{
					static ID3D11Texture2D* menu_tex = nullptr;
					if (!menu_tex)
					{
						D3D11_TEXTURE2D_DESC td{};
						td.Width = uwp_frontend::canvas_width;
						td.Height = uwp_frontend::canvas_height;
						td.MipLevels = 1;
						td.ArraySize = 1;
						td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
						td.SampleDesc.Count = 1;
						td.Usage = D3D11_USAGE_DEFAULT;
						dev->CreateTexture2D(&td, nullptr, &menu_tex);
						menu_changed = true;
					}
					if (menu_tex)
					{
						if (menu_changed)
							ctx->UpdateSubresource(menu_tex, 0, nullptr, menu_pixels, uwp_frontend::canvas_width * 4, 0);
						ID3D11Resource* target = nullptr;
						rtv->GetResource(&target);
						ctx->CopyResource(target, menu_tex);
						target->Release();
					}
					sc->Present(1, 0);
					continue;
				}
				static const float blue[4] = {0.10f, 0.25f, 0.60f, 1}, green[4] = {0.10f, 0.55f, 0.20f, 1}, red[4] = {0.70f, 0.12f, 0.12f, 1};
				const shell_state st = g_state;

				// Show the emulator's latest frame while it runs; otherwise the status color.
				const game_frame game = update_game_frame(dev, ctx, st);
				ID3D11Texture2D* frame_tex = game.texture;
				const bool have_frame = game.have_frame, frame_live = game.frame_live;

				if (show_loading_screen(dev, ctx, rtv, st, have_frame, frame_live))
				{
					// Drawn by show_loading_screen.
				}
				else if (have_frame)
				{
					ID3D11Resource* target = nullptr;
					rtv->GetResource(&target);
					ctx->CopyResource(target, frame_tex);
					target->Release();
				}
				else if (st != shell_state::failed || !show_error_screen(dev, ctx, rtv))
				{
					ctx->ClearRenderTargetView(rtv, st == shell_state::failed ? red : st == shell_state::finished ? green : blue);
				}
				const HRESULT hr_present = sc->Present(1, 0);

				static u32 frames = 0;
				static shell_state last_logged = shell_state::booting;
				if (++frames == 1 || FAILED(hr_present) || st != last_logged)
				{
					sys_log.notice("UWP: frame %u, state %u, Present: 0x%08x", frames, static_cast<u32>(st), static_cast<u32>(hr_present));
					last_logged = st;
				}
			}
			return S_OK;
		}
	};

	struct view_source final : inspectable_impl<winrt_min::IFrameworkViewSource>
	{
		view_source() : inspectable_impl(winrt_min::IID_IFrameworkViewSource) {}

		HRESULT STDMETHODCALLTYPE CreateView(winrt_min::IFrameworkView** out) override
		{
			*out = new view();
			return S_OK;
		}
	};

	// ---- XAML shell ----
	// The menu, the boot / error screens and the pause menu are XAML (uwp_xaml.cpp). This is the part that
	// stays here: the D3D11 device and composition swap chain behind the XAML game panel, the render thread
	// that presents the emulator's frames into it, and the state the XAML shell shows its overlays for.

	struct xaml_gfx
	{
		ID3D11Device* dev = nullptr;
		ID3D11DeviceContext* ctx = nullptr;
		IDXGISwapChain1* sc = nullptr;
		ID3D11RenderTargetView* rtv = nullptr;
	} g_xaml_gfx;

	// Written by the render thread, read by the XAML shell's tick.
	atomic_t<bool> g_xaml_have_frame{false}, g_xaml_frame_live{false};

	// A game that was started from the menu counts as booting until the emulator reports that it runs.
	shell_state effective_state()
	{
		const shell_state st = g_state;
		return st == shell_state::finished && uwp_frontend::in_game() ? shell_state::booting : st;
	}

	// UI thread: the swap chain the XAML game panel shows. The caller releases its reference.
	IDXGISwapChain1* create_xaml_swap_chain()
	{
		xaml_gfx& g = g_xaml_gfx;
		const D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
		D3D_FEATURE_LEVEL got_fl{};
		const HRESULT hr_dev = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 4, D3D11_SDK_VERSION, &g.dev, &got_fl, &g.ctx);
		sys_log.notice("UWP: D3D11CreateDevice: 0x%08x, feature level 0x%x", static_cast<u32>(hr_dev), static_cast<u32>(got_fl));
		if (FAILED(hr_dev))
			return nullptr;

		IDXGIDevice* dxdev = nullptr;
		IDXGIAdapter* adapter = nullptr;
		IDXGIFactory2* factory = nullptr;
		g.dev->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&dxdev));
		dxdev->GetAdapter(&adapter);
		adapter->GetParent(__uuidof(IDXGIFactory2), reinterpret_cast<void**>(&factory));
		DXGI_SWAP_CHAIN_DESC1 desc{};
		desc.Width = c_display_width;
		desc.Height = c_display_height;
		desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
		desc.SampleDesc.Count = 1;
		desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		desc.BufferCount = 2;
		desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		desc.Scaling = DXGI_SCALING_STRETCH;
		desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
		const HRESULT hr_sc = factory->CreateSwapChainForComposition(g.dev, &desc, nullptr, &g.sc);
		sys_log.notice("UWP: CreateSwapChainForComposition: 0x%08x", static_cast<u32>(hr_sc));
		if (SUCCEEDED(hr_sc))
		{
			ID3D11Texture2D* backbuffer = nullptr;
			g.sc->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuffer));
			g.dev->CreateRenderTargetView(backbuffer, nullptr, &g.rtv);
			backbuffer->Release();
			g.sc->AddRef();
		}
		factory->Release();
		adapter->Release();
		dxdev->Release();
		return SUCCEEDED(hr_sc) ? g.sc : nullptr;
	}

	// Presents the emulator's frames into the XAML game panel while a game boots or runs.
	DWORD WINAPI xaml_render_thread(void*)
	{
		const xaml_gfx& g = g_xaml_gfx;
		static const float dark[4] = {0.08f, 0.085f, 0.105f, 1};
		bool was_in_game = false;
		u32 frames = 0;
		HRESULT last_hr = S_OK;

		for (;;)
		{
			// Holding View + Menu opens the pause menu (checked here, between frames).
			if (uwp_frontend::poll_pause_combo())
				uwp_xaml::request_pause_menu();

			const bool in_game = uwp_frontend::in_game();
			const shell_state st = effective_state();
			if (!g.sc || !g.rtv || (!in_game && st != shell_state::running))
			{
				// The menu covers the panel: nothing to present.
				g_xaml_have_frame = false;
				g_xaml_frame_live = false;
				was_in_game = false;
				Sleep(33);
				continue;
			}

			const game_frame game = update_game_frame(g.dev, g.ctx, st, in_game && !was_in_game);
			was_in_game = in_game;
			g_xaml_have_frame = game.have_frame;
			g_xaml_frame_live = game.frame_live;

			if (game.have_frame)
			{
				ID3D11Resource* target = nullptr;
				g.rtv->GetResource(&target);
				g.ctx->CopyResource(target, game.texture);
				target->Release();
			}
			else
			{
				g.ctx->ClearRenderTargetView(g.rtv, dark);
			}
			const HRESULT hr_present = g.sc->Present(1, 0);
			if (++frames == 1 || hr_present != last_hr)
				sys_log.notice("UWP: XAML frame %u, state %u, Present: 0x%08x", frames, static_cast<u32>(st), static_cast<u32>(hr_present));
			if (hr_present == DXGI_ERROR_DEVICE_REMOVED || hr_present == DXGI_ERROR_DEVICE_RESET)
			{
				// A lost device fails Present at once: without this the thread spun and logged every call
				// (170000+ lines in a second of a 50 Cent crash log). Once, the reason (hung, reset, driver error).
				// Logged as the fatal error: the whole adapter is gone, and RSX dies a few ms later with a
				// misleading Vulkan "out of video/host memory" (50 Cent, SAW 2, PS Home on .75-.77).
				if (hr_present != last_hr)
				{
					const HRESULT reason = g.dev->GetDeviceRemovedReason();
					sys_log.fatal("UWP: the GPU device was lost (%s, 0x%08x)",
						reason == DXGI_ERROR_DEVICE_HUNG ? "device hung" : reason == DXGI_ERROR_DEVICE_RESET ? "device reset" :
						reason == DXGI_ERROR_DRIVER_INTERNAL_ERROR ? "driver internal error" : reason == DXGI_ERROR_DEVICE_REMOVED ? "device removed" :
						reason == DXGI_ERROR_INVALID_CALL ? "invalid call" : "other", static_cast<u32>(reason));
				}
				Sleep(100);
			}
			last_hr = hr_present;
		}
		return 0;
	}

	// What the XAML shell shows over the menu: the error screen, or the boot / compile progress (the same
	// rules as show_loading_screen() of the software-drawn menu). UI thread, every tick.
	void fill_overlay_state(uwp_xaml::overlay_state& ov)
	{
		if (g_hdd_moving)
		{
			ov.loading = true;
			ov.loading_over_game = false;
			ov.loading_title = "Moving your PS3 hard drive to the USB drive";
			ov.loading_detail = fmt::format("%llu MB copied so far.\n\nThis happens once: installed games, game data and saves move off the "
				"console's small app storage. Please keep the app open until the menu appears.", g_hdd_moved_bytes.load() >> 20);
			ov.loading_done = 0;
			ov.loading_total = 0;
			return;
		}
		const shell_state st = effective_state();
		if (st == shell_state::failed)
		{
			std::string text;
			{
				std::lock_guard lock(g_frame_mutex);
				text = g_fatal_text;
			}
			ov.error = true;
			ov.error_text = text.empty() ? std::string("The emulator stopped after a fatal error.") : text;
			return;
		}
		static bool showing = false;
		if (!uwp_frontend::in_game() || (st != shell_state::booting && st != shell_state::running))
		{
			showing = false;
			return;
		}

		static auto since = std::chrono::steady_clock::now();
		static auto last_shown = std::chrono::steady_clock::now();
		static bool was_compiling = false;
		static auto compile_since = std::chrono::steady_clock::now();

		const bool have_frame = g_xaml_have_frame, frame_live = g_xaml_frame_live;
		const u32 total = g_progr_ptotal, done = g_progr_pdone;
		const u32 ftotal = g_progr_ftotal, fdone = g_progr_fdone;
		const bool compiling = (total && done < total) || (ftotal && fdone < ftotal);
		const std::string text = compiling ? std::string() : std::string(g_progr_text);

		const auto now = std::chrono::steady_clock::now();
		if (compiling && !was_compiling)
			compile_since = now;
		was_compiling = compiling;
		// Over a picture, only when a compile has run 1.5 s (short on-demand compiles don't flash it).
		const bool long_compile = compiling && now - compile_since >= std::chrono::milliseconds(1500);

		if (frame_live || (have_frame && !long_compile) || (!compiling && (text.empty() || st == shell_state::running)))
		{
			showing = false;
			return;
		}
		// The elapsed time covers the whole compile (file by file, stage by stage, with short gaps between):
		// only restart it after 10 s without a screen.
		if (!showing)
		{
			showing = true;
			if (now - last_shown > std::chrono::seconds(10))
				since = now;
		}
		last_shown = now;

		const u64 secs = std::chrono::duration_cast<std::chrono::seconds>(now - since).count();
		std::string title = text, detail;
		if (compiling)
		{
			title = "Compiling PPU code";
			if (ftotal)
				fmt::append(detail, "File %u of %u", fdone, ftotal);
			if (total)
				fmt::append(detail, "%sModule %u of %u", ftotal ? ", " : "", done, total);
			detail += ". ";
		}
		fmt::append(detail, "%u:%02u elapsed.\n\nThe first start of a game or the system menu compiles its code for this console. "
			"Later starts reuse it.", secs / 60, secs % 60);

		ov.loading = true;
		ov.loading_over_game = have_frame;
		ov.loading_title = std::move(title);
		ov.loading_detail = std::move(detail);
		ov.loading_done = done;
		ov.loading_total = total;
	}

	int run_xaml_app()
	{
		uwp_xaml::host h;
		h.create_swap_chain = []() { return create_xaml_swap_chain(); };
		h.launched = []()
		{
			// The PS button (View + Menu) opens the XAML pause menu, not RPCS3's home menu overlay.
			pad::g_uwp_open_pause_menu = uwp_xaml::request_pause_menu;
			// RPCS3 threads need large stacks; give the emulator its own thread.
			CloseHandle(CreateThread(nullptr, 16 * 1024 * 1024, emulator_thread, nullptr, 0, nullptr));
			CloseHandle(CreateThread(nullptr, 1024 * 1024, xaml_render_thread, nullptr, 0, nullptr));
		};
		h.poll_overlay = [](uwp_xaml::overlay_state& ov) { fill_overlay_state(ov); };
		h.suspending = []() { uwp_frontend::suspend_game(); uwp_telemetry::on_suspend(); };
		h.resuming = []() { uwp_frontend::resume_game(); uwp_telemetry::on_resume(); };
		h.link = on_launch_link;
		// An empty LocalState/system_styles file keeps the standard (Windows 10) control styles.
		h.winui_styles = !fs::is_file(get_local_state_dir() + "system_styles");
		return uwp_xaml::run(h);
	}
}

// Used by the Vulkan renderer's UWP swapchain (Emu/RSX/VK/vkutils/swapchain_uwp.hpp).
void uwp_get_display_size(u32& width, u32& height)
{
	width = c_display_width;
	height = c_display_height;
}

void uwp_present_frame(const void* bgra_pixels, u32 width, u32 height)
{
	std::lock_guard spare_lock(g_frame_spare_mutex);
	g_frame_spare.assign(static_cast<const u8*>(bgra_pixels), static_cast<const u8*>(bgra_pixels) + usz{width} * height * 4);
	std::lock_guard lock(g_frame_mutex);
	g_frame_pixels.swap(g_frame_spare);
	g_frame_width = width;
	g_frame_height = height;
	g_frame_serial++;
}

// Called by the emulator for unrecoverable errors.
[[noreturn]] void report_fatal_error(std::string_view text, bool /*is_html*/ = false, bool /*include_help_text*/ = true)
{
	sys_log.fatal("%s", text);
	g_state = shell_state::failed;
	logs::listener::sync_all();
	// Keep the red screen up so the user can see it; the emulator thread stops here.
	for (;;)
		Sleep(INFINITE);
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
	RoInitialize(RO_INIT_MULTITHREADED);

	// The menu is XAML. An empty LocalState/legacy_ui file selects the software-drawn menu of the
	// earlier builds instead (a way back while the XAML shell is new on the console).
	if (!fs::is_file(get_local_state_dir() + "legacy_ui"))
	{
		if (run_xaml_app() == 0)
			return 0;
		// Application.Start failed before any window: fall through to the software-drawn menu.
		sys_log.error("UWP: the XAML shell didn't start, using the software-drawn menu");
	}

	winrt_min::ICoreApplication* app = nullptr;
	if (FAILED(winrt_min::get_factory(L"Windows.ApplicationModel.Core.CoreApplication", winrt_min::IID_ICoreApplication, &app)))
		return 1;
	auto* source = new view_source();
	app->Run(source);
	source->Release();
	app->Release();
	return 0;
}
