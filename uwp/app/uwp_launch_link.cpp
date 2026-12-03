#include "uwp_launch_link.h"

#include <cctype>

namespace uwp_launch_link
{
	namespace
	{
		bool is_space(char c)
		{
			return c == ' ' || c == '\t' || c == '\r' || c == '\n';
		}

		std::string_view trim(std::string_view s)
		{
			while (!s.empty() && is_space(s.front()))
				s.remove_prefix(1);
			while (!s.empty() && is_space(s.back()))
				s.remove_suffix(1);
			return s;
		}

		char lower(char c)
		{
			return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		}

		bool iequals(std::string_view a, std::string_view b)
		{
			if (a.size() != b.size())
				return false;
			for (std::size_t i = 0; i < a.size(); i++)
			{
				if (lower(a[i]) != lower(b[i]))
					return false;
			}
			return true;
		}

		bool iends_with(std::string_view s, std::string_view end)
		{
			return s.size() >= end.size() && iequals(s.substr(s.size() - end.size()), end);
		}

		int hex(char c)
		{
			if (c >= '0' && c <= '9')
				return c - '0';
			if (c >= 'a' && c <= 'f')
				return c - 'a' + 10;
			if (c >= 'A' && c <= 'F')
				return c - 'A' + 10;
			return -1;
		}

		// "&name=" starts the next parameter. Any other '&' belongs to the value: paths that a
		// frontend did not encode ("Rock & Roll Racing.iso") keep theirs.
		bool starts_parameter(std::string_view rest)
		{
			std::size_t i = 0;
			while (i < rest.size() && (std::isalnum(static_cast<unsigned char>(rest[i])) || rest[i] == '_'))
				i++;
			return i > 0 && i < rest.size() && rest[i] == '=' && std::isalpha(static_cast<unsigned char>(rest[0]));
		}

		// One token of a command line: quoted ("a b") or up to the next space. `s` moves past it.
		std::string_view take_token(std::string_view& s)
		{
			s = trim(s);
			if (s.empty())
				return {};
			if (s.front() == '"')
			{
				const std::size_t end = s.find('"', 1);
				const std::string_view token = s.substr(1, end == std::string_view::npos ? std::string_view::npos : end - 1);
				s = end == std::string_view::npos ? std::string_view() : s.substr(end + 1);
				return token;
			}
			const std::size_t end = s.find_first_of(" \t");
			const std::string_view token = s.substr(0, end);
			s = end == std::string_view::npos ? std::string_view() : s.substr(end);
			return token;
		}

		// What the command line asks to boot.
		std::string boot_target(std::string_view cmd)
		{
			std::string_view rest = trim(cmd);
			std::string_view probe = rest;
			const std::string_view first = take_token(probe);
			// The program name the other ports' links start with (xbsx2.exe, dolphin.exe): skip it.
			if (iends_with(first, ".exe") || iequals(first, "rpcs3"))
				rest = trim(probe);

			std::string target;
			if (!rest.empty() && rest.front() == '"')
				target = std::string(take_token(rest));
			else
				target = std::string(rest); // unquoted: the rest of the line, spaces and all

			for (char& c : target)
			{
				if (c == '\\')
					c = '/';
			}
			// PARAM.SFO (how some frontends import PS3 games): boot the folder it describes.
			if (iends_with(target, "/PARAM.SFO"))
				target.resize(target.size() - 10);
			return target;
		}

		// "scheme:..." with a valid scheme name (RFC 3986), as Windows.Foundation.Uri needs it.
		bool is_link(std::string_view s)
		{
			const std::size_t colon = s.find(':');
			if (colon == std::string_view::npos || colon == 0 || !std::isalpha(static_cast<unsigned char>(s[0])))
				return false;
			for (std::size_t i = 1; i < colon; i++)
			{
				const char c = s[i];
				if (!std::isalnum(static_cast<unsigned char>(c)) && c != '+' && c != '-' && c != '.')
					return false;
			}
			for (const char c : s)
			{
				if (is_space(c))
					return false;
			}
			return true;
		}
	}

	std::string percent_decode(std::string_view s)
	{
		std::string out;
		out.reserve(s.size());
		for (std::size_t i = 0; i < s.size(); i++)
		{
			if (s[i] == '%' && i + 2 < s.size() && hex(s[i + 1]) >= 0 && hex(s[i + 2]) >= 0)
			{
				out += static_cast<char>(hex(s[i + 1]) * 16 + hex(s[i + 2]));
				i += 2;
				continue;
			}
			out += s[i];
		}
		return out;
	}

	request parse(std::string_view uri)
	{
		request req;
		const std::size_t q = uri.find('?');
		if (q == std::string_view::npos)
			return req;

		std::string_view query = uri.substr(q + 1);
		while (!query.empty())
		{
			// The parameter runs to the next '&' that starts another one.
			std::size_t end = 0;
			for (;;)
			{
				end = query.find('&', end);
				if (end == std::string_view::npos || starts_parameter(query.substr(end + 1)))
					break;
				end++;
			}
			const std::string_view param = query.substr(0, end);
			query = end == std::string_view::npos ? std::string_view() : query.substr(end + 1);

			const std::size_t eq = param.find('=');
			if (eq == std::string_view::npos)
				continue;
			const std::string_view key = param.substr(0, eq);
			const std::string value = percent_decode(param.substr(eq + 1));
			if (iequals(key, "cmd"))
			{
				req.target = boot_target(value);
			}
			else if (iequals(key, "launchOnExit"))
			{
				const std::string_view link = trim(value);
				req.on_exit = is_link(link) ? std::string(link) : std::string();
			}
		}
		return req;
	}
}
