// Copyright (C) Explorer++ Project
// SPDX-License-Identifier: GPL-3.0-only
// See LICENSE in the top level directory

#include "stdafx.h"
#include "Explorer++.h"
#include "../Helper/WindowSubclass.h"
#include "AddNoteDialog.h"
#include "LifespanModel.h"
#include "LifespanOverviewDialog.h"
#include "SetLifespanDialog.h"
#include "AppServices.h"
#include "BrowserCommands.h"
#include "BrowserList.h"
#include "BrowserPaneView.h"
#include "BrowserView.h"
#include "Config.h"
#include "DestroyFilesDialog.h"
#include "DisplayWindow/DisplayWindow.h"
#include "FeatureList.h"
#include "FoldersPaneView.h"
#include "MainRebarView.h"
#include "MainResource.h"
#include "ModelessDialogHelper.h"
#include "NotesModel.h"
#include "NotesOverviewDialog.h"
#include "OptionsDialog.h"
#include "PlatformContext.h"
#include "Runtime.h"
#include "SelectColumnsDialog.h"
#include "ShellBrowser/ColumnHelper.h"
#include "ShellBrowser/NavigateParams.h"
#include "ShellBrowser/ShellBrowserImpl.h"
#include "ShellBrowser/ShellNavigationController.h"
#include "StatusBar.h"
#include "StatusBarView.h"
#include "TabBar.h"
#include "TabBarBacking.h"
#include "TabBarBackingView.h"
#include "../Helper/BulkClipboardWriter.h"
#include "../Helper/DpiCompatibility.h"
#include "../Helper/PidlHelper.h"
#include "../Helper/ShellHelper.h"
#include "../Helper/WindowHelper.h"
#include <boost/range/adaptor/map.hpp>
#include <glog/logging.h>
#include <wil/resource.h>
#include <algorithm>

namespace
{

constexpr int LIST_VIEW_ITEMS_PER_COLUMN = 30;
constexpr int REGEX_BAR_HEIGHT_96DPI = 26;

int CountRowsInFirstColumn(HWND listView, int itemCount)
{
	RECT firstRect;
	ListView_GetItemRect(listView, 0, &firstRect, LVIR_BOUNDS);

	for (int i = 1; i < itemCount; i++)
	{
		RECT rect;
		ListView_GetItemRect(listView, i, &rect, LVIR_BOUNDS);

		if (rect.left != firstRect.left)
		{
			return i;
		}
	}

	return itemCount;
}

// In list mode, the standard control wraps items into a new column once the client height is
// exhausted. Capping the height at a fixed number of rows makes every column hold exactly that
// many items. The row height the control uses for wrapping can differ from the rendered row
// height (observed at non-96 DPI), so the height is calibrated against the actual layout.
int CapListModeListViewHeight(HWND listView, int availableHeight)
{
	int itemCount = ListView_GetItemCount(listView);

	if (itemCount == 0)
	{
		return availableHeight;
	}

	RECT itemRect;

	if (!ListView_GetItemRect(listView, 0, &itemRect, LVIR_BOUNDS))
	{
		return availableHeight;
	}

	int itemHeight = itemRect.bottom - itemRect.top;

	if (itemHeight <= 0)
	{
		return availableHeight;
	}

	RECT windowRect;
	RECT clientRect;
	GetWindowRect(listView, &windowRect);
	GetClientRect(listView, &clientRect);
	int nonClientHeight = GetRectHeight(&windowRect) - GetRectHeight(&clientRect);
	int windowWidth = GetRectWidth(&windowRect);

	int height = std::min(availableHeight,
		static_cast<int>(itemRect.top) + LIST_VIEW_ITEMS_PER_COLUMN * itemHeight + nonClientHeight);

	if (itemCount <= LIST_VIEW_ITEMS_PER_COLUMN)
	{
		return height;
	}

	for (int attempt = 0; attempt < 5; attempt++)
	{
		SetWindowPos(listView, nullptr, 0, 0, windowWidth, height,
			SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

		int rows = CountRowsInFirstColumn(listView, itemCount);

		if (rows == LIST_VIEW_ITEMS_PER_COLUMN)
		{
			break;
		}

		int newHeight =
			nonClientHeight + MulDiv(height - nonClientHeight, LIST_VIEW_ITEMS_PER_COLUMN, rows);
		newHeight = std::min(newHeight, availableHeight);

		if (newHeight == height)
		{
			break;
		}

		height = newHeight;
	}

	return height;
}

} // namespace

void Explorerplusplus::OpenDefaultItem(OpenFolderDisposition openFolderDisposition)
{
	OpenItem(m_config->defaultTabDirectory, openFolderDisposition);
}

void Explorerplusplus::OpenItem(const std::wstring &itemPath,
	OpenFolderDisposition openFolderDisposition)
{
	unique_pidl_absolute pidlItem;
	HRESULT hr = ParseDisplayNameForNavigation(itemPath, pidlItem);

	if (SUCCEEDED(hr))
	{
		OpenItem(pidlItem.get(), openFolderDisposition);
	}
}

void Explorerplusplus::OpenItem(PCIDLIST_ABSOLUTE pidlItem,
	OpenFolderDisposition openFolderDisposition)
{
	SFGAOF attributes = SFGAO_FOLDER | SFGAO_STREAM | SFGAO_LINK;
	HRESULT hr = GetItemAttributes(pidlItem, &attributes);

	if (FAILED(hr))
	{
		return;
	}

	if (WI_AreAllFlagsSet(attributes, SFGAO_FOLDER | SFGAO_STREAM))
	{
		// This is container file. Examples of these files include:
		//
		// - .7z
		// - .cab
		// - .search-ms
		// - .zip

		if (m_config->openContainerFiles)
		{
			OpenFolderItem(pidlItem, openFolderDisposition);
		}
		else
		{
			OpenFileItem(pidlItem, L"");
		}
	}
	else if (WI_IsFlagSet(attributes, SFGAO_FOLDER))
	{
		OpenFolderItem(pidlItem, openFolderDisposition);
	}
	else if (WI_IsFlagSet(attributes, SFGAO_LINK))
	{
		OpenShortcutItem(pidlItem, openFolderDisposition);
	}
	else
	{
		OpenFileItem(pidlItem, L"");
	}
}

void Explorerplusplus::OpenShortcutItem(PCIDLIST_ABSOLUTE pidlItem,
	OpenFolderDisposition openFolderDisposition)
{
	unique_pidl_absolute target;
	HRESULT hr = MaybeResolveLinkTarget(m_hwnd, pidlItem, target);

	if (FAILED(hr))
	{
		// If the target doesn't exist, MaybeResolveLinkTarget() will show an error message to the
		// user. So, that case doesn't need to be handled at all here.
		return;
	}

	bool openAsFolder = false;

	SFGAOF targetAttributes = SFGAO_FOLDER | SFGAO_STREAM;
	hr = GetItemAttributes(target.get(), &targetAttributes);

	if (SUCCEEDED(hr))
	{
		bool isFolder = WI_IsFlagSet(targetAttributes, SFGAO_FOLDER)
			&& WI_IsFlagClear(targetAttributes, SFGAO_STREAM);
		bool isContainerFile = WI_IsFlagSet(targetAttributes, SFGAO_FOLDER)
			&& WI_IsFlagSet(targetAttributes, SFGAO_STREAM);

		openAsFolder = isFolder || (isContainerFile && m_config->openContainerFiles);
	}

	if (openAsFolder)
	{
		// This is a shortcut to a folder item or container file. In either case, it should be
		// opened here, rather than being opened via the shell (since opening the shortcut via the
		// shell will result in the item being opened in the default file manager).
		OpenFolderItem(target.get(), openFolderDisposition);
	}
	else
	{
		// If the shortcut file points to something other than a folder/container file, the shortcut
		// should be opened via the shell. It's important to do that, rather than executing the
		// target directly, since the shortcut can have various start options defined (e.g.
		// parameters, initial directory, window state). Those options won't be applied if the
		// target is simply executed.
		// This branch wil also be taken if the shortcut points to a .zip file and .zip file
		// handling is turned off. In that situation, the shortcut should still be opened via the
		// shell. That's because at least one of the shortcut options (window state) will be applied
		// when opening the shortcut. That won't be the case if the target is executed directly.
		OpenFileItem(pidlItem, L"");
	}
}

void Explorerplusplus::OpenFolderItem(PCIDLIST_ABSOLUTE pidlItem,
	OpenFolderDisposition openFolderDisposition)
{
	if (openFolderDisposition == OpenFolderDisposition::CurrentTab)
	{
		if (m_config->alwaysOpenNewTab)
		{
			openFolderDisposition = OpenFolderDisposition::ForegroundTab;
		}
	}
	else if (openFolderDisposition == OpenFolderDisposition::NewTabDefault)
	{
		openFolderDisposition = m_config->openTabsInForeground
			? OpenFolderDisposition::ForegroundTab
			: OpenFolderDisposition::BackgroundTab;
	}
	else if (openFolderDisposition == OpenFolderDisposition::NewTabAlternate)
	{
		openFolderDisposition = m_config->openTabsInForeground
			? OpenFolderDisposition::BackgroundTab
			: OpenFolderDisposition::ForegroundTab;
	}

	switch (openFolderDisposition)
	{
	case OpenFolderDisposition::CurrentTab:
	{
		Tab &tab = GetActivePane()->GetTabBar()->GetSelectedTab();
		auto navigateParams = NavigateParams::Normal(pidlItem);
		tab.GetShellBrowserImpl()->GetNavigationController()->Navigate(navigateParams);
	}
	break;

	case OpenFolderDisposition::BackgroundTab:
	{
		auto navigateParams = NavigateParams::Normal(pidlItem);
		GetActivePane()->GetTabBar()->CreateNewTab(navigateParams);
	}
	break;

	case OpenFolderDisposition::ForegroundTab:
	{
		auto navigateParams = NavigateParams::Normal(pidlItem);
		GetActivePane()->GetTabBar()->CreateNewTab(navigateParams, { .selected = true });
	}
	break;

	case OpenFolderDisposition::NewWindow:
		OpenDirectoryInNewWindow(pidlItem);
		break;

	default:
		DCHECK(false) << "Unhandled disposition";
		break;
	}
}

void Explorerplusplus::OpenDirectoryInNewWindow(PCIDLIST_ABSOLUTE pidlDirectory)
{
	if (m_appServices->GetFeatureList()->IsEnabled(Feature::MultipleWindowsPerSession))
	{
		BrowserCommands::NewWindow(this, m_appServices->GetBrowserWindowFactory(),
			{ { .pidl = pidlDirectory } });
	}
	else
	{
		// Create a new instance of this program, with the specified path as an argument.
		std::wstring path;
		GetDisplayName(pidlDirectory, SHGDN_FORPARSING, path);

		TCHAR szParameters[512];
		StringCchPrintf(szParameters, std::size(szParameters), _T("\"%s\""), path.c_str());

		LaunchCurrentProcess(m_hwnd, szParameters);
	}
}

void Explorerplusplus::OpenFileItem(const std::wstring &itemPath, const std::wstring &parameters)
{
	auto shellBrowser = GetActiveShellBrowserImpl();
	ExecuteFileAction(m_hwnd, itemPath, L"", parameters,
		shellBrowser->InVirtualFolder() ? L"" : shellBrowser->GetDirectoryPath().c_str());
}

void Explorerplusplus::OpenFileItem(PCIDLIST_ABSOLUTE pidlItem, const std::wstring &parameters)
{
	auto shellBrowser = GetActiveShellBrowserImpl();
	ExecuteFileAction(m_hwnd, pidlItem, L"", parameters,
		shellBrowser->InVirtualFolder() ? L"" : shellBrowser->GetDirectoryPath().c_str());
}

void Explorerplusplus::OnSize(UINT state)
{
	if (state == SIZE_MINIMIZED)
	{
		// There's no need to update the layout when the window is being minimized.
		return;
	}

	UpdateLayout();
}

concurrencpp::null_result Explorerplusplus::ScheduleUpdateLayout(WeakPtr<Explorerplusplus> self,
	Runtime *runtime)
{
	// This function is designed to be called from the UI thread and the call here will also resume
	// on the UI thread. Rather than immediately resuming, however, this call will result in a
	// message being posted. Therefore, this function will only resume once the message has been
	// processed.
	co_await concurrencpp::resume_on(runtime->GetUiThreadExecutor());

	if (!self)
	{
		co_return;
	}

	self->UpdateLayout();
}

void Explorerplusplus::UpdateLayout()
{
	if (GetLifecycleState() != LifecycleState::Main)
	{
		return;
	}

	if (m_performingLayout)
	{
		// A nested layout request (e.g. from a notification processed while a control is being
		// resized below) must not re-enter the layout; coalesce it into a posted layout instead.
		ScheduleUpdateLayout(m_weakPtrFactory.GetWeakPtr(), m_appServices->GetRuntime());
		return;
	}

	m_performingLayout = true;
	auto resetPerformingLayout = wil::scope_exit([this]() { m_performingLayout = false; });

	RECT mainWindowRect;
	GetClientRect(m_hwnd, &mainWindowRect);

	int mainWindowWidth = GetRectWidth(&mainWindowRect);
	int mainWindowHeight = GetRectHeight(&mainWindowRect);

	int indentBottom = 0;
	int indentTop = 0;
	int indentRight = 0;
	int indentLeft = 0;

	auto &dpiCompatibility = DpiCompatibility::GetInstance();

	m_treeViewWidth = std::clamp(m_treeViewWidth,
		dpiCompatibility.ScaleValue(m_view.GetFoldersPaneView()->GetHWND(), TREEVIEW_MINIMUM_WIDTH),
		static_cast<int>(TREEVIEW_MAXIMUM_WIDTH_PERCENTAGE * mainWindowWidth));
	m_displayWindowWidth = std::max(m_displayWindowWidth,
		dpiCompatibility.ScaleValue(m_displayWindow->GetHWND(), DISPLAY_WINDOW_MINIMUM_WIDTH));
	m_displayWindowHeight = std::max(m_displayWindowHeight,
		dpiCompatibility.ScaleValue(m_displayWindow->GetHWND(), DISPLAY_WINDOW_MINIMUM_HEIGHT));

	auto *mainRebarView = m_view.GetMainRebarView();
	auto rebarHeight = mainRebarView->GetHeight();
	SetWindowPos(mainRebarView->GetHWND(), nullptr, 0, 0, mainWindowWidth, rebarHeight,
		SWP_NOZORDER | SWP_NOMOVE);

	int indentRebar = rebarHeight;

	if (m_config->showStatusBar.get())
	{
		RECT statusBarRect;
		GetWindowRect(m_statusBar->GetView()->GetHWND(), &statusBarRect);
		indentBottom += GetRectHeight(&statusBarRect);
	}

	if (m_config->showDisplayWindow.get())
	{
		if (m_config->displayWindowVertical.get())
		{
			indentRight += m_displayWindowWidth;
		}
		else
		{
			indentBottom += m_displayWindowHeight;
		}
	}

	// The regex bar sits between the display window / tab strip and the status bar, so it never
	// overlaps them; the listview shrinks by its height.
	indentBottom += dpiCompatibility.ScaleValue(m_hwnd, REGEX_BAR_HEIGHT_96DPI);

	if (m_config->showFolders.get())
	{
		indentLeft = m_treeViewWidth;
	}

	int tabWindowHeight = GetActivePane()->GetTabBar()->GetView()->GetTabStripHeight();

	indentTop = indentRebar;

	if (m_bShowTabBar)
	{
		if (!m_config->showTabBarAtBottom.get())
		{
			indentTop += tabWindowHeight;
		}
	}

	/* <---- Tab control + backing ----> */

	int tabBackingLeft;
	int tabBackingWidth;

	if (m_config->extendTabControl.get())
	{
		tabBackingLeft = 0;
		tabBackingWidth = mainWindowWidth;
	}
	else
	{
		tabBackingLeft = indentLeft;
		tabBackingWidth = mainWindowWidth - indentLeft - indentRight;
	}

	UINT showFlags = (m_bShowTabBar ? SWP_SHOWWINDOW : SWP_HIDEWINDOW) | SWP_NOZORDER;

	int tabTop;

	if (!m_config->showTabBarAtBottom.get())
	{
		tabTop = indentRebar;
	}
	else
	{
		tabTop = mainWindowHeight - indentBottom - tabWindowHeight;
	}

	/* If we're showing the tab bar at the bottom of the listview,
	the only thing that will change is the top coordinate. */
	SetWindowPos(m_view.GetBrowserPaneView()->GetTabBarBackingView()->GetHWND(), nullptr,
		tabBackingLeft, tabTop, tabBackingWidth, tabWindowHeight, showFlags);

	SetWindowPos(GetActivePane()->GetTabBar()->GetHWND(), nullptr, 0, 0, tabBackingWidth,
		tabWindowHeight, SWP_SHOWWINDOW | SWP_NOZORDER);

	int foldersPaneTop;

	if (m_config->extendTabControl.get() && !m_config->showTabBarAtBottom.get())
	{
		foldersPaneTop = indentTop;
	}
	else
	{
		foldersPaneTop = indentRebar;
	}

	/* <---- Folders pane + child windows ----> */

	int foldersPaneHeight;

	if (m_config->extendTabControl.get() && m_config->showTabBarAtBottom.get() && m_bShowTabBar)
	{
		foldersPaneHeight = mainWindowHeight - indentBottom - foldersPaneTop - tabWindowHeight;
	}
	else
	{
		foldersPaneHeight = mainWindowHeight - indentBottom - foldersPaneTop;
	}

	SetWindowPos(m_view.GetFoldersPaneView()->GetHWND(), nullptr, 0, foldersPaneTop,
		m_treeViewWidth, foldersPaneHeight,
		(m_config->showFolders.get() ? SWP_SHOWWINDOW : SWP_HIDEWINDOW) | SWP_NOZORDER);

	/* <---- Display window ----> */

	UINT displayWindowShowFlags =
		(m_config->showDisplayWindow.get() ? SWP_SHOWWINDOW : SWP_HIDEWINDOW) | SWP_NOZORDER;

	if (m_config->displayWindowVertical.get())
	{
		SetWindowPos(m_displayWindow->GetHWND(), nullptr, mainWindowWidth - indentRight,
			indentRebar, m_displayWindowWidth, mainWindowHeight - indentRebar - indentBottom,
			displayWindowShowFlags);
	}
	else
	{
		SetWindowPos(m_displayWindow->GetHWND(), nullptr, 0, mainWindowHeight - indentBottom,
			mainWindowWidth, m_displayWindowHeight, displayWindowShowFlags);
	}

	/* <---- ALL listview windows ----> */

	for (auto &tab : GetActivePane()->GetTabBar()->GetAllTabs() | boost::adaptors::map_values)
	{
		showFlags = SWP_NOZORDER;

		if (GetActivePane()->GetTabBar()->IsTabSelected(*tab))
		{
			showFlags |= SWP_SHOWWINDOW;
		}

		int width = mainWindowWidth - indentLeft - indentRight;
		int height = mainWindowHeight - indentBottom - indentTop;

		if (m_config->showTabBarAtBottom.get() && m_bShowTabBar)
		{
			height -= tabWindowHeight;
		}

		if (GetActivePane()->GetTabBar()->IsTabSelected(*tab)
			&& tab->GetShellBrowserImpl()->GetViewMode() == ViewMode::List)
		{
			height = CapListModeListViewHeight(tab->GetShellBrowserImpl()->GetListView(), height);
		}

		SetWindowPos(tab->GetShellBrowserImpl()->GetListView(), NULL, indentLeft, indentTop, width,
			height, showFlags);
	}

	/* <---- Status bar ----> */

	RECT statusBarRect;
	GetWindowRect(m_statusBar->GetView()->GetHWND(), &statusBarRect);

	UINT statusBarShowFlags =
		(m_config->showStatusBar.get() ? SWP_SHOWWINDOW : SWP_HIDEWINDOW) | SWP_NOZORDER;
	SetWindowPos(m_statusBar->GetView()->GetHWND(), nullptr, 0,
		mainWindowHeight - GetRectHeight(&statusBarRect), mainWindowWidth,
		GetRectHeight(&statusBarRect), statusBarShowFlags);

	if (m_regexEdit)
	{
		int regexBarHeight = dpiCompatibility.ScaleValue(m_hwnd, REGEX_BAR_HEIGHT_96DPI);
		int regexTop = mainWindowHeight - indentBottom;

		if (m_config->showDisplayWindow.get() && !m_config->displayWindowVertical.get())
		{
			regexTop += m_displayWindowHeight;
		}

		int regexMargin = dpiCompatibility.ScaleValue(m_hwnd, 4);
		int regexPadding = dpiCompatibility.ScaleValue(m_hwnd, 3);
		int regexCountWidth = dpiCompatibility.ScaleValue(m_hwnd, 70);
		int regexEditHeight = regexBarHeight - 2 * regexPadding;

		SetWindowPos(m_regexEdit, nullptr, regexMargin, regexTop + regexPadding,
			mainWindowWidth - 3 * regexMargin - regexCountWidth, regexEditHeight, SWP_NOZORDER);
		SetWindowPos(m_regexCount, nullptr, mainWindowWidth - regexMargin - regexCountWidth,
			regexTop + regexPadding, regexCountWidth, regexEditHeight, SWP_NOZORDER);
	}

	// Re-assert the list-mode minimum window height once items exist. At startup the track-size
	// clamp runs before the list has items (no row pitch to measure), so a restored window can be
	// too short for 30 rows and nothing revisits it later.
	int minHeight = GetListModeMinTrackHeight();

	if (minHeight > 0)
	{
		RECT windowRect;
		GetWindowRect(m_hwnd, &windowRect);
		int currentHeight = GetRectHeight(&windowRect);

		if (currentHeight < minHeight)
		{
			RECT workArea = {};
			SystemParametersInfo(SPI_GETWORKAREA, 0, &workArea, 0);
			int targetHeight = std::min(minHeight, GetRectHeight(&workArea));

			if (currentHeight < targetHeight)
			{
				SetWindowPos(m_hwnd, nullptr, 0, 0, GetRectWidth(&windowRect), targetHeight,
					SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
			}
		}
	}

	auto res = RedrawWindow(m_hwnd, nullptr, nullptr, RDW_ALLCHILDREN);
	CHECK(res);
}

// Minimum window track height that still leaves room for a full 30-row column in list mode.
// The rendered row pitch is used plus a two-row margin: the control's internal wrap unit can
// differ from (and exceed) the rendered pitch, so the margin guarantees at least 30 rows fit;
// the height cap then converges the column to exactly 30 rows.
int Explorerplusplus::GetListModeMinTrackHeight()
{
	if (GetLifecycleState() != LifecycleState::Main)
	{
		return 0;
	}

	auto *tabBar = GetActivePane()->GetTabBar();

	if (tabBar->GetAllTabs().empty())
	{
		return 0;
	}

	Tab &tab = tabBar->GetSelectedTab();

	if (tab.GetShellBrowserImpl()->GetViewMode() != ViewMode::List)
	{
		return 0;
	}

	HWND listView = tab.GetShellBrowserImpl()->GetListView();
	int rowPitch = 0;
	RECT itemRect;

	if (ListView_GetItemRect(listView, 0, &itemRect, LVIR_BOUNDS))
	{
		rowPitch = itemRect.bottom - itemRect.top;
	}

	if (rowPitch <= 0)
	{
		rowPitch = HIWORD(ListView_GetItemSpacing(listView, TRUE));
	}

	if (rowPitch <= 0)
	{
		return 0;
	}

	RECT listViewWindowRect;
	RECT listViewClientRect;
	GetWindowRect(listView, &listViewWindowRect);
	GetClientRect(listView, &listViewClientRect);
	int listViewNonClientHeight =
		GetRectHeight(&listViewWindowRect) - GetRectHeight(&listViewClientRect);
	int minListHeight =
		(LIST_VIEW_ITEMS_PER_COLUMN + 2) * rowPitch + listViewNonClientHeight;

	int chromeHeight = m_view.GetMainRebarView()->GetHeight();

	chromeHeight +=
		DpiCompatibility::GetInstance().ScaleValue(m_hwnd, REGEX_BAR_HEIGHT_96DPI);

	int tabWindowHeight = tabBar->GetView()->GetTabStripHeight();

	if (m_bShowTabBar && !m_config->showTabBarAtBottom.get())
	{
		chromeHeight += tabWindowHeight;
	}

	if (m_config->showStatusBar.get())
	{
		RECT statusBarRect;
		GetWindowRect(m_statusBar->GetView()->GetHWND(), &statusBarRect);
		chromeHeight += GetRectHeight(&statusBarRect);
	}

	if (m_config->showDisplayWindow.get() && !m_config->displayWindowVertical.get())
	{
		chromeHeight += m_displayWindowHeight;
	}

	if (m_bShowTabBar && m_config->showTabBarAtBottom.get())
	{
		chromeHeight += tabWindowHeight;
	}

	RECT mainWindowRect;
	RECT mainClientrect;
	GetWindowRect(m_hwnd, &mainWindowRect);
	GetClientRect(m_hwnd, &mainClientrect);
	int mainNonClientHeight = GetRectHeight(&mainWindowRect) - GetRectHeight(&mainClientrect);

	return chromeHeight + minListHeight + mainNonClientHeight;
}

void Explorerplusplus::OnDisplayWindowResized(WPARAM wParam)
{
	if (m_config->displayWindowVertical.get())
	{
		m_displayWindowWidth = LOWORD(wParam);
	}
	else
	{
		m_displayWindowHeight = HIWORD(wParam);
	}

	UpdateLayout();
}

/* Cycle through the current views. */
void Explorerplusplus::OnToolbarViews()
{
	Tab &selectedTab = GetActivePane()->GetTabBar()->GetSelectedTab();
	selectedTab.GetShellBrowserImpl()->CycleViewMode(true);
}

void Explorerplusplus::OnAppCommand(UINT cmd)
{
	switch (cmd)
	{
	case APPCOMMAND_BROWSER_BACKWARD:
		/* This will cancel any menu that may be shown
		at the moment. */
		SendMessage(m_hwnd, WM_CANCELMODE, 0, 0);
		m_commandController.ExecuteCommand(IDM_GO_BACK);
		break;

	case APPCOMMAND_BROWSER_FORWARD:
		SendMessage(m_hwnd, WM_CANCELMODE, 0, 0);
		m_commandController.ExecuteCommand(IDM_GO_FORWARD);
		break;

	case APPCOMMAND_BROWSER_HOME:
		m_commandController.ExecuteCommand(IDA_HOME);
		break;

	case APPCOMMAND_BROWSER_FAVORITES:
		break;

	case APPCOMMAND_BROWSER_REFRESH:
		SendMessage(m_hwnd, WM_CANCELMODE, 0, 0);
		m_commandController.ExecuteCommand(IDM_VIEW_REFRESH);
		break;

	case APPCOMMAND_BROWSER_SEARCH:
		m_commandController.ExecuteCommand(IDM_TOOLS_SEARCH);
		break;

	case APPCOMMAND_CLOSE:
		m_commandController.ExecuteCommand(IDM_FILE_CLOSETAB);
		break;

	case APPCOMMAND_CUT:
		m_commandController.ExecuteCommand(IDM_EDIT_CUT);
		break;

	case APPCOMMAND_COPY:
		m_commandController.ExecuteCommand(IDM_EDIT_COPY);
		break;

	case APPCOMMAND_HELP:
		m_commandController.ExecuteCommand(IDM_HELP_ONLINE_DOCUMENTATION);
		break;

	case APPCOMMAND_NEW:
		break;

	case APPCOMMAND_PASTE:
		OnPaste();
		break;

	case APPCOMMAND_UNDO:
		m_fileActionHandler.Undo();
		break;

	case APPCOMMAND_REDO:
		break;
	}
}

void Explorerplusplus::CopyColumnInfoToClipboard()
{
	const auto &currentColumns = m_pActiveShellBrowser->GetCurrentColumnSet();

	std::wstring strColumnInfo;
	int nActiveColumns = 0;

	for (const auto &column : currentColumns)
	{
		if (column.checked)
		{
			strColumnInfo += GetColumnName(m_resourceLoader, column.type) + L"\t";

			nActiveColumns++;
		}
	}

	/* Remove the trailing tab. */
	strColumnInfo = strColumnInfo.substr(0, strColumnInfo.size() - 1);

	strColumnInfo += _T("\r\n");

	int iItem = -1;

	while ((iItem = ListView_GetNextItem(m_hActiveListView, iItem, LVNI_SELECTED)) != -1)
	{
		for (int i = 0; i < nActiveColumns; i++)
		{
			TCHAR szText[64];
			ListView_GetItemText(m_hActiveListView, iItem, i, szText, std::size(szText));

			strColumnInfo += std::wstring(szText) + _T("\t");
		}

		strColumnInfo = strColumnInfo.substr(0, strColumnInfo.size() - 1);

		strColumnInfo += _T("\r\n");
	}

	/* Remove the trailing newline. */
	strColumnInfo = strColumnInfo.substr(0, strColumnInfo.size() - 2);

	BulkClipboardWriter clipboardWriter(m_platformContext->GetClipboardStore());
	clipboardWriter.WriteText(strColumnInfo);
}

void Explorerplusplus::CreateRegexBar()
{
	m_regexEdit = CreateWindowEx(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 0, 0,
		m_hwnd, nullptr, GetModuleHandle(nullptr), nullptr);
	CHECK(m_regexEdit);

	Edit_SetCueBannerText(m_regexEdit, L"Regex highlight (Esc clears)");
	SendMessage(m_regexEdit, WM_SETFONT, SendMessage(m_hwnd, WM_GETFONT, 0, 0), TRUE);

	m_regexEditSubclass = std::make_unique<WindowSubclass>(m_regexEdit,
		[this](HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) -> LRESULT
		{
			if (msg == WM_KEYDOWN && wParam == VK_ESCAPE)
			{
				SetWindowText(m_regexEdit, L"");
				return 0;
			}

			return DefSubclassProc(hwnd, msg, wParam, lParam);
		});

	m_regexCount = CreateWindow(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_RIGHT | SS_CENTERIMAGE,
		0, 0, 0, 0, m_hwnd, nullptr, GetModuleHandle(nullptr), nullptr);
	CHECK(m_regexCount);

	SendMessage(m_regexCount, WM_SETFONT, SendMessage(m_hwnd, WM_GETFONT, 0, 0), TRUE);
}

void Explorerplusplus::OnRegexChanged()
{
	auto *model = m_appServices->GetRegexHighlightModel();

	int length = GetWindowTextLength(m_regexEdit);
	std::wstring pattern;
	pattern.resize(length + 1);
	GetWindowText(m_regexEdit, pattern.data(), length + 1);
	pattern.resize(length);

	model->SetPattern(pattern);

	int count = 0;

	if (model->IsActive() && m_pActiveShellBrowser)
	{
		int numItems = m_pActiveShellBrowser->GetNumItems();

		for (int i = 0; i < numItems; i++)
		{
			if (model->Matches(m_pActiveShellBrowser->GetItemName(i)))
			{
				count++;
			}
		}
	}

	std::wstring label =
		pattern.empty() ? L"" : (model->IsValid() ? std::to_wstring(count) : L"invalid");
	SetWindowText(m_regexCount, label.c_str());

	if (m_pActiveShellBrowser)
	{
		RedrawWindow(m_pActiveShellBrowser->GetListView(), nullptr, nullptr, RDW_INVALIDATE);
	}
}

void Explorerplusplus::OnDirectoryContentsChanged(const ShellBrowser *shellBrowser)
{
	const auto *tab = shellBrowser->GetTab();
	UpdateDisplayWindow(*tab);

	// The list-mode height cap is measured from the first item, so it can only be applied once
	// items exist.
	if (GetActivePane()->GetTabBar()->IsTabSelected(*tab)
		&& shellBrowser->GetViewMode() == ViewMode::List)
	{
		UpdateLayout();
	}

	OnRegexChanged();
}

void Explorerplusplus::OnCloneWindow()
{
	std::wstring currentDirectory = m_pActiveShellBrowser->GetDirectoryPath();

	TCHAR szQuotedCurrentDirectory[MAX_PATH];
	StringCchPrintf(szQuotedCurrentDirectory, std::size(szQuotedCurrentDirectory), _T("\"%s\""),
		currentDirectory.c_str());

	LaunchCurrentProcess(m_hwnd, szQuotedCurrentDirectory);
}

ShellBrowserImpl *Explorerplusplus::GetActiveShellBrowserImpl() const
{
	return m_pActiveShellBrowser;
}

TabBar *Explorerplusplus::GetTabBar() const
{
	return GetActivePane()->GetTabBar();
}

void Explorerplusplus::OnShowHiddenFiles()
{
	Tab &tab = GetActivePane()->GetTabBar()->GetSelectedTab();
	tab.GetShellBrowserImpl()->SetShowHidden(!tab.GetShellBrowserImpl()->GetShowHidden());
	tab.GetShellBrowserImpl()->GetNavigationController()->Refresh();
}

void Explorerplusplus::FocusActiveTab()
{
	Tab &selectedTab = GetActivePane()->GetTabBar()->GetSelectedTab();
	SetFocus(selectedTab.GetShellBrowserImpl()->GetListView());
}

bool Explorerplusplus::OnActivate(int activationState, bool minimized)
{
	// This may be called while the window is being constructed, before it has been added to the
	// browser list. In that case, the window won't be visible and there's no need to try and set it
	// as the active browser.
	if (IsWindowVisible(m_hwnd) && activationState != WA_INACTIVE && !minimized)
	{
		m_browserList->SetLastActive(this);
	}

	if (activationState == WA_INACTIVE)
	{
		m_lastActiveWindow = GetFocus();
	}
	else
	{
		if (!minimized && m_lastActiveWindow)
		{
			SetFocus(m_lastActiveWindow);
			return true;
		}
	}

	return false;
}

void Explorerplusplus::OnDestroyFiles()
{
	std::list<std::wstring> fullFilenameList;
	int iItem = -1;

	while ((iItem = ListView_GetNextItem(m_hActiveListView, iItem, LVNI_SELECTED)) != -1)
	{
		std::wstring fullFilename = m_pActiveShellBrowser->GetItemFullName(iItem);
		fullFilenameList.push_back(fullFilename);
	}

	auto *destroyFilesDialog = DestroyFilesDialog::Create(m_resourceLoader, m_hwnd,
		fullFilenameList, m_config->globalFolderSettings.showFriendlyDates);
	destroyFilesDialog->ShowModalDialog();
}

void Explorerplusplus::OnShowOptions()
{
	CreateOrSwitchToModelessDialog(m_appServices->GetModelessDialogList(), L"OptionsDialog",
		[this]
		{
			return OptionsDialog::Create(m_resourceLoader, m_hwnd,
				m_appServices->GetAppController(), m_config, m_appServices->GetDarkModeManager(),
				m_appServices->GetWindowThemeManager(), this);
		});
}

void Explorerplusplus::OnResolveLink()
{
	TCHAR szFullFileName[MAX_PATH];
	TCHAR szPath[MAX_PATH];
	HRESULT hr;
	int iItem;

	iItem = ListView_GetNextItem(m_hActiveListView, -1, LVNI_FOCUSED);

	if (iItem != -1)
	{
		std::wstring shortcutFileName = m_pActiveShellBrowser->GetItemFullName(iItem);

		hr = FileOperations::ResolveLink(m_hwnd, 0, shortcutFileName.c_str(), szFullFileName,
			std::size(szFullFileName));

		if (hr == S_OK)
		{
			/* Strip the filename, just leaving the path component. */
			StringCchCopy(szPath, std::size(szPath), szFullFileName);
			PathRemoveFileSpec(szPath);

			Tab &newTab = GetActivePane()->GetTabBar()->CreateNewTab(szPath, { .selected = true });

			if (newTab.GetShellBrowser()->GetDirectoryPath() == szPath)
			{
				wil::com_ptr_nothrow<IShellFolder> parent;
				hr = SHBindToObject(nullptr, newTab.GetShellBrowser()->GetDirectory().Raw(),
					nullptr, IID_PPV_ARGS(&parent));

				if (hr == S_OK)
				{
					auto *filename = PathFindFileName(szFullFileName);
					assert(filename != szFullFileName);

					PidlAbsolute pidl;
					hr = CreateSimplePidl(filename, pidl, parent.get());

					if (SUCCEEDED(hr))
					{
						m_pActiveShellBrowser->SelectItems({ pidl.Raw() });
					}
				}
			}

			SetFocus(m_hActiveListView);
		}
	}
}

void Explorerplusplus::OnSelectColumns()
{
	auto *selectColumnsDialog = SelectColumnsDialog::Create(m_resourceLoader, m_hwnd,
		GetActivePane()->GetTabBar()->GetSelectedTab().GetShellBrowserImpl());
	selectColumnsDialog->ShowModalDialog();
}

void Explorerplusplus::OnShowAllNotes()
{
	auto *notesDialog = NotesOverviewDialog::Create(m_resourceLoader, m_hwnd,
		m_appServices->GetNotesModel(),
		GetActivePane()->GetTabBar()->GetSelectedTab().GetShellBrowserImpl());
	notesDialog->ShowModalDialog();
}

void Explorerplusplus::OnAddNote()
{
	auto path = MaybeGetFirstSelectedItemPath();

	if (!path)
	{
		return;
	}

	auto *addNoteDialog = AddNoteDialog::Create(m_resourceLoader, m_hwnd,
		m_appServices->GetNotesModel(),
		GetActivePane()->GetTabBar()->GetSelectedTab().GetShellBrowserImpl(), *path);
	addNoteDialog->ShowModalDialog();
	UpdateDisplayWindow(GetActivePane()->GetTabBar()->GetSelectedTab());
}

void Explorerplusplus::OnDeleteNote()
{
	auto path = MaybeGetFirstSelectedItemPath();

	if (!path)
	{
		return;
	}

	m_appServices->GetNotesModel()->RemoveNote(*path);
	GetActivePane()->GetTabBar()->GetSelectedTab().GetShellBrowserImpl()->RefreshNoteColumn();
	UpdateDisplayWindow(GetActivePane()->GetTabBar()->GetSelectedTab());
}

void Explorerplusplus::OnShowAllLifespans()
{
	auto *lifespansDialog = LifespanOverviewDialog::Create(m_resourceLoader, m_hwnd,
		m_appServices->GetLifespanModel(),
		GetActivePane()->GetTabBar()->GetSelectedTab().GetShellBrowserImpl());
	lifespansDialog->ShowModalDialog();
	UpdateDisplayWindow(GetActivePane()->GetTabBar()->GetSelectedTab());
}

void Explorerplusplus::OnSetLifespan()
{
	auto path = MaybeGetFirstSelectedItemPath();

	if (!path)
	{
		return;
	}

	auto *setLifespanDialog = SetLifespanDialog::Create(m_resourceLoader, m_hwnd,
		m_appServices->GetLifespanModel(),
		GetActivePane()->GetTabBar()->GetSelectedTab().GetShellBrowserImpl(), *path);
	setLifespanDialog->ShowModalDialog();
	UpdateDisplayWindow(GetActivePane()->GetTabBar()->GetSelectedTab());
}

void Explorerplusplus::OnCancelLifespan()
{
	auto path = MaybeGetFirstSelectedItemPath();

	if (!path)
	{
		return;
	}

	m_appServices->GetLifespanModel()->RemoveLifespan(*path);
	GetActivePane()->GetTabBar()->GetSelectedTab().GetShellBrowserImpl()->RefreshLifespanColumn();
	UpdateDisplayWindow(GetActivePane()->GetTabBar()->GetSelectedTab());
}

std::optional<std::wstring> Explorerplusplus::MaybeGetFirstSelectedItemPath() const
{
	int selectedItem = ListView_GetNextItem(m_hActiveListView, -1, LVNI_SELECTED);

	if (selectedItem == -1)
	{
		return std::nullopt;
	}

	return m_pActiveShellBrowser->GetItemFullName(selectedItem);
}
