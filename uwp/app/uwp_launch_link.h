#pragma once

// Launch links: how a frontend (RetroPass, ES-DE, LaunchPass) starts a PS3 game in this app.
//
//   rpcs3:?cmd=rpcs3.exe "E%3A%5CPS3%5CGAMES%5CDemon's Souls.iso"&launchOnExit=retropass:
//
// The manifest registers the rpcs3: protocol for the main app. `cmd` is a command line in the style
// of the other Xbox emulator ports (xbsx2:, dolphin:, ppsspp:): an optional program name, then what
// to boot, quoted or not, percent-encoded or not. That is a game folder, an .iso, an EBOOT.BIN, a
// PARAM.SFO (its folder is booted), an installed game's title ID (BLUS30443) or "xmb".
// `launchOnExit` is the link the app opens when that game ends; then it closes, so the frontend is
// back in front. Without it the app stays open on its menu, as when it is started from Dev Home.
//
// No RPCS3 dependencies: the host test (uwp/app/test/launch_link_test.cpp) builds it on its own.

#include <string>
#include <string_view>

namespace uwp_launch_link
{
	struct request
	{
		// What to boot, with '/' separators; empty: only open the app.
		std::string target;
		// The link to open when the game ends, empty: none (or it was not a link: "scheme:...").
		std::string on_exit;
	};

	// Reads the link the app was activated with (Uri.RawUri). Never throws.
	request parse(std::string_view uri);

	// %XX sequences decoded; anything else, including '+' and broken sequences, is kept as it is.
	std::string percent_decode(std::string_view s);
}
