// Copyright (C) Explorer++ Project
// SPDX-License-Identifier: GPL-3.0-only
// See LICENSE in the top level directory

#pragma once

#include <regex>
#include <string>

// Holds the live regex highlight pattern entered in the regex bar. Matching items are highlighted
// with a background color in the list view; the item set itself is never filtered.
class RegexHighlightModel
{
public:
	void SetPattern(const std::wstring &pattern)
	{
		m_pattern = pattern;
		m_valid = false;

		if (pattern.empty())
		{
			return;
		}

		try
		{
			m_regex.assign(pattern, std::regex_constants::ECMAScript | std::regex_constants::icase);
			m_valid = true;
		}
		catch (const std::regex_error &)
		{
			m_valid = false;
		}
	}

	const std::wstring &GetPattern() const
	{
		return m_pattern;
	}

	bool IsValid() const
	{
		return m_valid;
	}

	bool IsActive() const
	{
		return m_valid && !m_pattern.empty();
	}

	bool Matches(const std::wstring &name) const
	{
		return IsActive() && std::regex_search(name, m_regex);
	}

private:
	std::wstring m_pattern;
	std::wregex m_regex;
	bool m_valid = false;
};