// Copyright (C) Explorer++ Project
// SPDX-License-Identifier: GPL-3.0-only
// See LICENSE in the top level directory

#pragma once

#include <boost/core/noncopyable.hpp>
#include <wil/resource.h>
#include <memory>

class BrowserList;
class WindowSubclass;

class HotkeyManager : private boost::noncopyable
{
public:
	explicit HotkeyManager(const BrowserList *browserList);
	~HotkeyManager();

private:
	static constexpr int HOTKEY_ID = 1;

	LRESULT MessageWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
	void OnHotkey();

	const BrowserList *const m_browserList;
	wil::unique_hwnd m_messageWindow;
	std::unique_ptr<WindowSubclass> m_messageWindowSubclass;
	bool m_hotkeyRegistered = false;
};