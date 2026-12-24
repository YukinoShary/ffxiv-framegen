#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <string>

namespace ffxiv_framegen
{
	struct ModelFile
	{
		std::string version; // "a.b.c.d"; anything else counts as unreadable
		std::uint64_t size = 0;
	};

	inline std::array<unsigned, 4> parse_file_version(const std::string &text)
	{
		std::array<unsigned, 4> v{};
		if (std::sscanf(text.c_str(), "%u.%u.%u.%u", &v[0], &v[1], &v[2], &v[3]) != 4)
			return {};
		return v;
	}

	// Whether the runtime copy of a game file has to be replaced: it is older,
	// unreadable, or damaged. A newer copy was put there on purpose and stays.
	inline bool staged_model_outdated(const ModelFile &source, const ModelFile &staged)
	{
		const auto from = parse_file_version(source.version);
		const auto to = parse_file_version(staged.version);
		return to < from || (to == from && staged.size != source.size);
	}
}
