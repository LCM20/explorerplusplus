// Copyright (C) Explorer++ Project
// SPDX-License-Identifier: GPL-3.0-only
// See LICENSE in the top level directory

#include "stdafx.h"
#include "HotkeyManager.h"
#include "BrowserList.h"
#include "BrowserWindow.h"
#include "../Helper/MessageWindowHelper.h"
#include "../Helper/WindowSubclass.h"
#include <ExDisp.h>

namespace
{

std::wstring GetForegroundExplorerDirectory()
{
	HWND foregroundWindow = GetForegroundWindow();

	if (!foregroundWindow)
	{
		return {};
	}

	wchar_t className[32];

	if (GetClassName(foregroundWindow, className, ARRAYSIZE(className)) == 0)
	{
		return {};
	}

	if (lstrcmp(className, L"CabinetWClass") != 0 && lstrcmp(className, L"ExploreWClass") != 0)
	{
		return {};
	}

	wil::com_ptr_nothrow<IShellWindows> shellWindows;
	HRESULT hr = CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER,
		IID_PPV_ARGS(&shellWindows));

	if (FAILED(hr))
	{
		return {};
	}

	long count = 0;
	hr = shellWindows->get_Count(&count);

	if (FAILED(hr))
	{
		return {};
	}

	for (long i = 0; i < count; i++)
	{
		VARIANT index = {};
		index.vt = VT_I4;
		index.lVal = i;

		wil::com_ptr_nothrow<IDispatch> dispatch;
		hr = shellWindows->Item(index, &dispatch);

		if (FAILED(hr) || !dispatch)
		{
			continue;
		}

		auto webBrowser = dispatch.try_query<IWebBrowser2>();

		if (!webBrowser)
		{
			continue;
		}

		SHANDLE_PTR windowHandle = 0;
		hr = webBrowser->get_HWND(&windowHandle);

		if (FAILED(hr) || reinterpret_cast<HWND>(windowHandle) != foregroundWindow)
		{
			continue;
		}

		wil::unique_bstr locationUrl;
		hr = webBrowser->get_LocationURL(&locationUrl);

		// Virtual folders (e.g. This PC or Control Panel) don't have a location URL.
		if (FAILED(hr) || !locationUrl || SysStringLen(locationUrl.get()) == 0)
		{
			return {};
		}

		wil::unique_cotaskmem_string path;
		hr = PathCreateFromUrlAlloc(locationUrl.get(), &path, 0);

		if (FAILED(hr))
		{
			return {};
		}

		return path.get();
	}

	return {};
}

}

HotkeyManager::HotkeyManager(const BrowserList *browserList) : m_browserList(browserList)
{
	m_messageWindow = MessageWindowHelper::CreateMessageOnlyWindow();
	m_messageWindowSubclass = std::make_unique<WindowSubclass>(m_messageWindow.get(),
		std::bind_front(&HotkeyManager::MessageWindowProc, this));

	m_hotkeyRegistered = RegisterHotKey(m_messageWindow.get(), HOTKEY_ID,
		MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'E');

	if (!m_hotkeyRegistered)
	{
		LOG(INFO) << "Failed to register the global hotkey (error: " << GetLastError() << ")";
	}
}

HotkeyManager::~HotkeyManager()
{
	if (m_hotkeyRegistered)
	{
		UnregisterHotKey(m_messageWindow.get(), HOTKEY_ID);
	}
}

LRESULT HotkeyManager::MessageWindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	if (msg == WM_HOTKEY && wParam == HOTKEY_ID)
	{
		OnHotkey();
		return 0;
	}

	return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void HotkeyManager::OnHotkey()
{
	auto directory = GetForegroundExplorerDirectory();

	if (directory.empty())
	{
		return;
	}

	auto *browser = m_browserList->GetLastActive();

	if (!browser)
	{
		return;
	}

	browser->OpenItem(directory, OpenFolderDisposition::ForegroundTab);

	// The hotkey is pressed while Windows Explorer is in the foreground, so this process doesn't
	// have foreground activation rights and a plain SetForegroundWindow would be rejected. Sharing
	// the foreground thread's input queue temporarily lets Activate() bring the window to the front.
	HWND foregroundWindow = GetForegroundWindow();
	DWORD foregroundThreadId = GetWindowThreadProcessId(foregroundWindow, nullptr);
	DWORD currentThreadId = GetCurrentThreadId();
	bool attached = false;

	if (foregroundThreadId != 0 && foregroundThreadId != currentThreadId)
	{
		attached = AttachThreadInput(currentThreadId, foregroundThreadId, TRUE);
	}

	browser->Activate();

	if (attached)
	{
		AttachThreadInput(currentThreadId, foregroundThreadId, FALSE);
	}
}