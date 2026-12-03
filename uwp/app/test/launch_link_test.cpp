// Host test for the launch link parser:
//   c++ -std=c++20 -I uwp/app uwp/app/uwp_launch_link.cpp uwp/app/test/launch_link_test.cpp -o /tmp/link_test && /tmp/link_test

#include "uwp_launch_link.h"

#include <cstdio>

int main()
{
	struct test_case { const char* uri; const char* target; const char* on_exit; };
	static constexpr test_case cases[] =
	{
		// RetroPass: the path quoted and percent-encoded (Uri.EscapeDataString), launchOnExit as is.
		{"rpcs3:?cmd=rpcs3.exe \"E%3A%5CPS3%5CGAMES%5CDemon's%20Souls.iso\"&launchOnExit=retropass:", "E:/PS3/GAMES/Demon's Souls.iso", "retropass:"},
		// ES-DE style: quoted, not encoded; the '&' in the name stays in the path.
		{"rpcs3:?cmd=rpcs3.exe \"E:\\Games\\PS3\\Rock & Roll Racing.iso\"", "E:/Games/PS3/Rock & Roll Racing.iso", ""},
		// No program name, unquoted path with spaces.
		{"rpcs3:?cmd=E:\\PS3\\My Game\\PS3_GAME\\USRDIR\\EBOOT.BIN", "E:/PS3/My Game/PS3_GAME/USRDIR/EBOOT.BIN", ""},
		// An installed game by title ID; an encoded launchOnExit.
		{"rpcs3:?cmd=rpcs3.exe BLUS30443&launchOnExit=retropass%3A", "BLUS30443", "retropass:"},
		{"rpcs3:?cmd=xmb", "xmb", ""},
		// Only open the app.
		{"rpcs3:", "", ""},
		{"rpcs3:?cmd=rpcs3.exe", "", ""},
		// launchOnExit that is not a link is dropped.
		{"rpcs3:?cmd=a.iso&launchOnExit=not a link", "a.iso", ""},
		{"rpcs3:?cmd=a.iso&launchOnExit=:nothing", "a.iso", ""},
		// PARAM.SFO: its folder.
		{"rpcs3:?cmd=\"E:\\PS3\\Game\\PS3_GAME\\PARAM.SFO\"", "E:/PS3/Game/PS3_GAME", ""},
		// Keys in any case, a quoted program name.
		{"rpcs3:?CMD=\"RPCS3.EXE\" \"E:\\a b.iso\"&LaunchOnExit=retropass:", "E:/a b.iso", "retropass:"},
		// Unknown parameters are skipped, in any order.
		{"rpcs3:?launchOnExit=retropass:&foo=bar&cmd=rpcs3.exe \"E%3A%5Ca.iso\"", "E:/a.iso", "retropass:"},
		// '+' is not a space; broken escapes stay.
		{"rpcs3:?cmd=rpcs3.exe \"E:\\C++ 100%zz.iso\"", "E:/C++ 100%zz.iso", ""},
		// Arguments after the quoted path are ignored.
		{"rpcs3:?cmd=rpcs3.exe \"E:\\a.iso\" --no-gui&launchOnExit=es-de:", "E:/a.iso", "es-de:"},
	};

	int failed = 0;
	for (const auto& c : cases)
	{
		const uwp_launch_link::request r = uwp_launch_link::parse(c.uri);
		if (r.target != c.target || r.on_exit != c.on_exit)
		{
			std::printf("FAIL %s\n  target  '%s' (want '%s')\n  on_exit '%s' (want '%s')\n", c.uri, r.target.c_str(), c.target, r.on_exit.c_str(), c.on_exit);
			failed++;
		}
	}
	std::printf("%d of %zu launch link cases failed\n", failed, sizeof(cases) / sizeof(cases[0]));
	return failed ? 1 : 0;
}
