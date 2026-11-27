// Copyright (C) Explorer++ Project
// SPDX-License-Identifier: GPL-3.0-only
// See LICENSE in the top level directory

#include "stdafx.h"
#include "TabView.h"
#include "Icon.h"
#include "MainResource.h"
#include "ResourceLoader.h"
#include "SystemFontHelper.h"
#include "TabViewDelegate.h"
#include "ThemeManager.h"
#include "../Helper/Controls.h"
#include "../Helper/DoubleBufferedPaint.h"
#include "../Helper/DpiCompatibility.h"
#include "../Helper/LayoutHelper.h"
#include "../Helper/ScopedDCState.h"
#include "../Helper/TabHelper.h"
#include "../Helper/WindowHelper.h"
#include "../Helper/WindowSubclass.h"
#include <wil/resource.h>
#include <windowsx.h>
#include <algorithm>

namespace
{

// The tab strip uses a larger font than the default system font (9pt) so that tab titles are
// easier to read.
LOGFONT GetTabStripDefaultFont()
{
	auto font = GetDefaultSystemFontForDefaultDpi();
	font.lfHeight = MulDiv(font.lfHeight, 10, 9);
	return font;
}

} // namespace

void TabViewItem::SetParent(TabView *parent)
{
	m_parent = parent;
}

void TabViewItem::SetDoubleClickedCallback(MouseEventCallback doubleClickedCallback)
{
	m_doubleClickedCallback = std::move(doubleClickedCallback);
}

void TabViewItem::SetMiddleClickedCallback(MouseEventCallback middleClickedCallback)
{
	m_middleClickedCallback = std::move(middleClickedCallback);
}

void TabViewItem::SetRightClickedCallback(MouseEventCallback rightClickedCallback)
{
	m_rightClickedCallback = std::move(rightClickedCallback);
}

void TabViewItem::OnDoubleClicked(const MouseEvent &event)
{
	if (m_doubleClickedCallback)
	{
		m_doubleClickedCallback(event);
	}
}

void TabViewItem::OnMiddleClicked(const MouseEvent &event)
{
	if (m_middleClickedCallback)
	{
		m_middleClickedCallback(event);
	}
}

void TabViewItem::OnRightClicked(const MouseEvent &event)
{
	if (m_rightClickedCallback)
	{
		m_rightClickedCallback(event);
	}
}

void TabViewItem::NotifyParentOfUpdate() const
{
	if (m_parent)
	{
		m_parent->UpdateTab(this);
	}
}

TabView::TabView(ViewBase *parent, DWORD style, const ThemeManager *themeManager,
	const Config *config, const ResourceLoader *resourceLoader) :
	ViewBase(CreateContainer(parent)),
	m_themeManager(themeManager),
	m_resourceLoader(resourceLoader),
	m_config(config),
	m_fontSetter(GetHWND(), config, GetTabStripDefaultFont())
{
	UNREFERENCED_PARAMETER(style);

	UpdateDpiDependentResources();

	CreateRow();

	RECT displayRect = { 0, 0, 0, 0 };
	TabCtrl_AdjustRect(m_rows[0].hwnd, true, &displayRect);
	m_rowHeight = std::abs(displayRect.top);

	AddSubclass(
		std::make_unique<WindowSubclass>(GetHWND(), std::bind_front(&TabView::WndProc, this)));
	AddSubclass(std::make_unique<WindowSubclass>(parent->GetHWND(),
		std::bind_front(&TabView::ParentWndProc, this)));

	m_fontSetter.fontUpdatedSignal.AddObserver(std::bind_front(&TabView::OnFontUpdated, this));

	// The initial WM_SETFONT from MainFontSetter's constructor ran before this window's subclass
	// (which stores the font) was installed, so re-apply it now that the font can be received.
	m_fontSetter.RefreshFont();
}

TabView::~TabView() = default;

HWND TabView::CreateContainer(ViewBase *parent)
{
	static bool classRegistered = false;

	if (!classRegistered)
	{
		auto res = RegisterContainerClass();
		CHECK_NE(res, 0);

		classRegistered = true;
	}

	HWND hwnd = CreateWindow(CLASS_NAME, L"", WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN, 0, 0, 0,
		0, parent->GetHWND(), nullptr, GetModuleHandle(nullptr), nullptr);
	CHECK(hwnd);
	return hwnd;
}

ATOM TabView::RegisterContainerClass()
{
	WNDCLASS windowClass = {};
	windowClass.lpfnWndProc = DefWindowProc;
	windowClass.hCursor = LoadCursor(nullptr, IDC_ARROW);
	windowClass.lpszClassName = CLASS_NAME;
	windowClass.hInstance = GetModuleHandle(nullptr);
	windowClass.style = CS_DBLCLKS;
	return RegisterClass(&windowClass);
}

HWND TabView::CreateRow()
{
	HWND hwnd = CreateTabControl(GetHWND(),
		WS_CHILD | TCS_FOCUSNEVER | TCS_RAGGEDRIGHT | TCS_TOOLTIPS | WS_CLIPSIBLINGS);
	CHECK(hwnd);

	TabRow row;
	row.hwnd = hwnd;

	auto tooltipControl = TabCtrl_GetToolTips(hwnd);

	if (tooltipControl)
	{
		row.tooltipFontSetter =
			std::make_unique<MainFontSetter>(tooltipControl, m_config, GetTabStripDefaultFont());
	}

	SendMessage(hwnd, WM_SETFONT, SendMessage(GetHWND(), WM_GETFONT, 0, 0), TRUE);
	TabCtrl_SetPadding(hwnd, m_horizontalPadding, m_verticalPadding);

	if (m_imageList)
	{
		TabCtrl_SetImageList(hwnd, m_imageList);
	}

	AddSubclass(
		std::make_unique<WindowSubclass>(hwnd, std::bind_front(&TabView::RowWndProc, this)));

	m_rows.push_back(std::move(row));
	return hwnd;
}

void TabView::SetDelegate(TabViewDelegate *delegate)
{
	m_delegate = delegate;
}

int TabView::AddTab(std::unique_ptr<TabViewItem> tabItem, int index)
{
	CHECK(index >= 0 && index <= GetNumTabs());

	tabItem->SetParent(this);
	m_tabs.insert(m_tabs.begin() + index, std::move(tabItem));

	if (GetNumTabs() == 1)
	{
		m_selectedIndex = 0;
	}
	else if (m_selectedIndex && index <= *m_selectedIndex)
	{
		++*m_selectedIndex;
	}

	RebuildRows();

	return index;
}

void TabView::UpdateTab(const TabViewItem *tabItem)
{
	if (m_rebuilding)
	{
		// Applying the update now would modify rows that the in-progress rebuild is iterating.
		// Queue it and apply once the rebuild finishes.
		auto *item = const_cast<TabViewItem *>(tabItem);

		if (std::find(m_pendingTabUpdates.begin(), m_pendingTabUpdates.end(), item)
			== m_pendingTabUpdates.end())
		{
			m_pendingTabUpdates.push_back(item);
		}

		return;
	}

	int index = GetIndexOfTabItem(tabItem);

	auto originalIconIndex = MaybeGetTabIconIndex(index);

	auto text = tabItem->GetText();
	auto iconIndex = tabItem->GetIconIndex();

	auto *row = RowForIndex(index);

	TCITEM tcItem = {};
	tcItem.mask = TCIF_TEXT | TCIF_IMAGE;
	tcItem.pszText = text.data();
	tcItem.iImage = iconIndex ? *iconIndex : -1;
	auto res = TabCtrl_SetItem(row->hwnd, index - row->startIndex, &tcItem);
	CHECK(res);

	if (originalIconIndex && *originalIconIndex != iconIndex)
	{
		MaybeRemoveIcon(*originalIconIndex);
	}

	RebuildRows();
}

int TabView::MoveTab(int fromIndex, int toIndex)
{
	CHECK(IsValidIndex(fromIndex));
	CHECK(IsValidIndex(toIndex));

	if (fromIndex == toIndex)
	{
		return fromIndex;
	}

	auto tabItem = std::move(m_tabs[fromIndex]);
	m_tabs.erase(m_tabs.begin() + fromIndex);
	m_tabs.insert(m_tabs.begin() + toIndex, std::move(tabItem));

	if (m_selectedIndex)
	{
		int selection = *m_selectedIndex;

		if (selection == fromIndex)
		{
			selection = toIndex;
		}
		else if (fromIndex < toIndex && selection > fromIndex && selection <= toIndex)
		{
			selection--;
		}
		else if (fromIndex > toIndex && selection >= toIndex && selection < fromIndex)
		{
			selection++;
		}

		m_selectedIndex = selection;
	}

	RebuildRows();

	if (m_delegate)
	{
		m_delegate->OnTabMoved(fromIndex, toIndex);
	}

	return toIndex;
}

int TabView::GetIndexOfTabItem(const TabViewItem *tabItem) const
{
	int numTabs = GetNumTabs();

	for (int i = 0; i < numTabs; i++)
	{
		if (m_tabs[i].get() == tabItem)
		{
			return i;
		}
	}

	LOG(FATAL) << "Couldn't determine index for tab";
}

void TabView::RemoveTab(int index)
{
	CHECK(IsValidIndex(index));

	auto iconIndex = MaybeGetTabIconIndex(index);

	m_tabs.erase(m_tabs.begin() + index);

	bool selectionChanged = false;

	if (m_selectedIndex)
	{
		if (*m_selectedIndex == index)
		{
			if (GetNumTabs() > 0)
			{
				m_selectedIndex = std::min(index, GetNumTabs() - 1);
				selectionChanged = true;
			}
			else
			{
				m_selectedIndex.reset();
			}
		}
		else if (*m_selectedIndex > index)
		{
			--*m_selectedIndex;
		}
	}

	RebuildRows();

	if (iconIndex)
	{
		MaybeRemoveIcon(*iconIndex);
	}

	if (selectionChanged)
	{
		OnSelectionChanged();
	}
}

std::optional<int> TabView::MaybeGetTabIconIndex(int index) const
{
	const auto *row = RowForIndex(index);

	TCITEM tcItem = {};
	tcItem.mask = TCIF_IMAGE;
	auto res = TabCtrl_GetItem(row->hwnd, index - row->startIndex, &tcItem);
	CHECK(res);

	if (tcItem.iImage == -1)
	{
		return std::nullopt;
	}

	return tcItem.iImage;
}

void TabView::MaybeRemoveIcon(int iconIndex)
{
	if (m_delegate && m_delegate->ShouldRemoveIcon(iconIndex))
	{
		// The image list is shared by all rows, so the image is removed once here and the item
		// indices in every row are adjusted manually (TCM_REMOVEIMAGE would only adjust one row).
		ImageList_Remove(m_imageList, iconIndex);

		for (auto &row : m_rows)
		{
			int numItems = TabCtrl_GetItemCount(row.hwnd);

			for (int i = 0; i < numItems; i++)
			{
				TCITEM tcItem = {};
				tcItem.mask = TCIF_IMAGE;
				auto res = TabCtrl_GetItem(row.hwnd, i, &tcItem);
				CHECK(res);

				if (tcItem.iImage > iconIndex)
				{
					tcItem.iImage--;
					res = TabCtrl_SetItem(row.hwnd, i, &tcItem);
					CHECK(res);
				}
			}
		}
	}
}

void TabView::SetImageList(HIMAGELIST imageList)
{
	// It only makes sense to set the image list once (i.e. there shouldn't be any previous image
	// list set).
	DCHECK(!m_imageList);

	m_imageList = imageList;

	for (auto &row : m_rows)
	{
		TabCtrl_SetImageList(row.hwnd, imageList);
	}
}

TabViewItem *TabView::GetTabAtIndex(int index) const
{
	CHECK(IsValidIndex(index));
	return m_tabs[index].get();
}

void TabView::SelectTabAtIndex(int index)
{
	CHECK(IsValidIndex(index));

	if (m_selectedIndex && *m_selectedIndex == index)
	{
		return;
	}

	m_selectedIndex = index;

	ApplySelectionToRows();
	InvalidateRows();

	OnSelectionChanged();
}

int TabView::GetSelectedIndex() const
{
	CHECK(m_selectedIndex) << "No selected tab";
	return *m_selectedIndex;
}

std::optional<int> TabView::MaybeGetSelectedIndex() const
{
	return m_selectedIndex;
}

void TabView::ApplySelectionToRows()
{
	for (auto &row : m_rows)
	{
		int localSelection = -1;

		if (m_selectedIndex && *m_selectedIndex >= row.startIndex &&
			*m_selectedIndex < row.startIndex + row.numTabs)
		{
			localSelection = *m_selectedIndex - row.startIndex;
		}

		TabCtrl_SetCurSel(row.hwnd, localSelection);
	}
}

void TabView::InvalidateRows()
{
	RedrawWindow(GetHWND(), nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

int TabView::GetTabStripHeight() const
{
	int numRows = std::max<int>(1, static_cast<int>(m_rows.size()));
	return numRows * m_rowHeight;
}

void TabView::RebuildRows()
{
	if (m_rebuilding)
	{
		// A nested rebuild (e.g. from a message processed inside the synchronous repaint below)
		// would mutate m_rows mid-iteration. Defer it instead.
		PostMessage(GetHWND(), WM_APP_REBUILD_REQUEST, 0, 0);
		return;
	}

	m_rebuilding = true;

	// Gather the current item data (keyed by tab item) so that text and image indices are
	// preserved across the rebuild, rather than being re-derived from the tab items.
	std::unordered_map<TabViewItem *, TabItemData> itemData;

	for (const auto &row : m_rows)
	{
		int numItems = TabCtrl_GetItemCount(row.hwnd);

		for (int i = 0; i < numItems; i++)
		{
			TCITEM tcItem = {};
			tcItem.mask = TCIF_PARAM | TCIF_IMAGE;
			auto res = TabCtrl_GetItem(row.hwnd, i, &tcItem);
			CHECK(res);

			auto *tabItem = reinterpret_cast<TabViewItem *>(tcItem.lParam);
			itemData[tabItem] = { TabHelper::GetItemText(row.hwnd, i), tcItem.iImage };
		}
	}

	int numTabs = GetNumTabs();
	int previousNumRows = static_cast<int>(m_rows.size());

	SendMessage(GetHWND(), WM_SETREDRAW, FALSE, 0);

	// Measurement pass: lay every tab out in a single (very wide) row to obtain the width the
	// control assigns to each one.
	SetWindowPos(m_rows[0].hwnd, nullptr, 0, 0, 32767, std::max(m_rowHeight, 1),
		SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

	for (auto &row : m_rows)
	{
		TabCtrl_DeleteAllItems(row.hwnd);
	}

	std::vector<int> widths(numTabs);

	for (int i = 0; i < numTabs; i++)
	{
		InsertTabItem(m_rows[0].hwnd, i, i, itemData);

		RECT itemRect;
		auto res = TabCtrl_GetItemRect(m_rows[0].hwnd, i, &itemRect);
		CHECK(res);
		widths[i] = GetRectWidth(&itemRect);
	}

	RECT displayRect = { 0, 0, 0, 0 };
	TabCtrl_AdjustRect(m_rows[0].hwnd, true, &displayRect);
	m_rowHeight = std::abs(displayRect.top);

	RECT clientRect;
	auto res = GetClientRect(GetHWND(), &clientRect);
	DCHECK(res);
	int clientWidth = GetRectWidth(&clientRect);

	// Greedily fill each row, matching the wrap behavior of a multiline tab control.
	std::vector<int> rowStarts = { 0 };
	int currentRowWidth = 0;

	for (int i = 0; i < numTabs; i++)
	{
		if (i > 0 && clientWidth > 0 && currentRowWidth + widths[i] > clientWidth)
		{
			rowStarts.push_back(i);
			currentRowWidth = widths[i];
		}
		else
		{
			currentRowWidth += widths[i];
		}
	}

	int numRows = static_cast<int>(rowStarts.size());

	while (static_cast<int>(m_rows.size()) < numRows)
	{
		CreateRow();
	}

	while (static_cast<int>(m_rows.size()) > numRows)
	{
		DestroyWindow(m_rows.back().hwnd);
		m_rows.pop_back();
	}

	for (int r = 0; r < numRows; r++)
	{
		auto &row = m_rows[r];
		row.startIndex = rowStarts[r];
		row.numTabs = (r + 1 < numRows ? rowStarts[r + 1] : numTabs) - row.startIndex;

		SetWindowPos(row.hwnd, nullptr, 0, r * m_rowHeight, std::max(clientWidth, 0), m_rowHeight,
			SWP_NOZORDER | SWP_NOACTIVATE);
		ShowWindow(row.hwnd, SW_SHOW);

		TabCtrl_DeleteAllItems(row.hwnd);

		for (int i = row.startIndex; i < row.startIndex + row.numTabs; i++)
		{
			InsertTabItem(row.hwnd, i - row.startIndex, i, itemData);
		}
	}

	ApplySelectionToRows();

	SendMessage(GetHWND(), WM_SETREDRAW, TRUE, 0);
	// Asynchronous invalidate only: a synchronous repaint here would process foreign messages
	// (e.g. cross-thread icon-fetch completions) inside the rebuild, re-entering tab mutation.
	RedrawWindow(GetHWND(), nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);

	m_rebuilding = false;

	if (numRows != previousNumRows)
	{
		PostMessage(GetHWND(), WM_APP_ROWS_UPDATED, 0, 0);
	}

	if (!m_pendingTabUpdates.empty())
	{
		auto pending = std::move(m_pendingTabUpdates);
		m_pendingTabUpdates.clear();

		for (auto *item : pending)
		{
			bool stillPresent = false;

			for (const auto &tab : m_tabs)
			{
				if (tab.get() == item)
				{
					stillPresent = true;
					break;
				}
			}

			if (stillPresent)
			{
				UpdateTab(item);
			}
		}
	}
}

void TabView::InsertTabItem(HWND rowHwnd, int localIndex, int globalIndex,
	const std::unordered_map<TabViewItem *, TabItemData> &itemData)
{
	auto *tabItem = m_tabs[globalIndex].get();

	std::wstring text;
	int image;

	auto it = itemData.find(tabItem);

	if (it != itemData.end())
	{
		text = it->second.text;
		image = it->second.image;
	}
	else
	{
		text = tabItem->GetText();
		auto iconIndex = tabItem->GetIconIndex();
		image = iconIndex ? *iconIndex : -1;
	}

	TCITEM tcItem = {};
	tcItem.mask = TCIF_TEXT | TCIF_IMAGE | TCIF_PARAM;
	tcItem.pszText = text.data();
	tcItem.iImage = image;
	tcItem.lParam = reinterpret_cast<LPARAM>(tabItem);
	int insertedIndex = TabCtrl_InsertItem(rowHwnd, localIndex, &tcItem);
	CHECK_NE(insertedIndex, -1);
}

TabView::TabRow *TabView::RowForHwnd(HWND hwnd)
{
	for (auto &row : m_rows)
	{
		if (row.hwnd == hwnd)
		{
			return &row;
		}
	}

	return nullptr;
}

TabView::TabRow *TabView::RowForIndex(int index)
{
	return const_cast<TabRow *>(std::as_const(*this).RowForIndex(index));
}

const TabView::TabRow *TabView::RowForIndex(int index) const
{
	for (const auto &row : m_rows)
	{
		if (index >= row.startIndex && index < row.startIndex + row.numTabs)
		{
			return &row;
		}
	}

	LOG(FATAL) << "Couldn't determine row for tab at index " << index;
}

int TabView::RowIndexForHwnd(HWND hwnd) const
{
	for (size_t i = 0; i < m_rows.size(); i++)
	{
		if (m_rows[i].hwnd == hwnd)
		{
			return static_cast<int>(i);
		}
	}

	LOG(FATAL) << "Couldn't determine row index for window";
}

LRESULT TabView::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
		HANDLE_MSG(hwnd, WM_MOUSEWHEEL, OnMouseWheel);

	case WM_LBUTTONDOWN:
		if (OnLeftButtonDown({ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) }))
		{
			return 0;
		}
		break;

	case WM_LBUTTONUP:
		OnLeftButtonUp({ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) });
		break;

	case WM_MOUSEMOVE:
		OnMouseMove({ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) });
		break;

	case WM_MOUSELEAVE:
		if (m_hotItemIndex)
		{
			m_hotItemIndex.reset();
			InvalidateRows();
		}
		break;

	case WM_CAPTURECHANGED:
		OnCaptureChanged(reinterpret_cast<HWND>(lParam));
		break;

	case WM_LBUTTONDBLCLK:
		OnLeftButtonDoubleClick({ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) },
			static_cast<UINT>(wParam));
		break;

	case WM_MBUTTONDOWN:
		OnMiddleButtonDown({ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) },
			static_cast<UINT>(wParam));
		break;

	case WM_MBUTTONUP:
		OnMiddleButtonUp({ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) }, static_cast<UINT>(wParam));
		break;

	case WM_RBUTTONUP:
		OnRightButtonUp({ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) }, static_cast<UINT>(wParam));
		break;

	case WM_NOTIFY:
	{
		auto *nmhdr = reinterpret_cast<LPNMHDR>(lParam);

		if (nmhdr->code == TCN_SELCHANGE)
		{
			auto *row = RowForHwnd(nmhdr->hwndFrom);

			if (row)
			{
				int localSelection = TabCtrl_GetCurSel(row->hwnd);

				if (localSelection >= 0)
				{
					SelectTabAtIndex(row->startIndex + localSelection);
				}
			}
		}
		else if (nmhdr->code == TTN_GETDISPINFO)
		{
			for (const auto &row : m_rows)
			{
				if (nmhdr->hwndFrom == TabCtrl_GetToolTips(row.hwnd))
				{
					int globalIndex = row.startIndex + static_cast<int>(nmhdr->idFrom);

					if (IsValidIndex(globalIndex))
					{
						OnGetDispInfo(reinterpret_cast<NMTTDISPINFO *>(lParam), globalIndex);
					}

					break;
				}
			}
		}
		break;
	}

	case WM_SETFONT:
		// DefWindowProc doesn't handle WM_SETFONT / WM_GETFONT, so the font has to be stored here.
		// MainFontSetter fires fontUpdatedSignal after sending this message, which propagates the
		// font to the rows and rebuilds them.
		m_font = reinterpret_cast<HFONT>(wParam);
		return 0;

	case WM_GETFONT:
		return reinterpret_cast<LRESULT>(m_font);

	case WM_SIZE:
		RebuildRows();
		break;

	case WM_APP_ROWS_UPDATED:
		sizeUpdatedSignal.m_signal();
		break;

	case WM_APP_REBUILD_REQUEST:
		RebuildRows();
		break;

	case WM_DPICHANGED_AFTERPARENT:
		UpdateDpiDependentResources();
		RebuildRows();
		sizeUpdatedSignal.m_signal();
		break;

	case WM_ERASEBKGND:
	{
		RECT clientRect;
		GetClientRect(hwnd, &clientRect);
		DrawThemeParentBackground(hwnd, reinterpret_cast<HDC>(wParam), &clientRect);
		return 1;
	}

	case WM_PRINTCLIENT:
	{
		RECT clientRect;
		GetClientRect(hwnd, &clientRect);
		DrawThemeParentBackground(hwnd, reinterpret_cast<HDC>(wParam), &clientRect);
		return 0;
	}

	case WM_PAINT:
		OnPaint();
		return 0;
	}

	return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT TabView::RowWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	auto toContainerPoint = [this, hwnd](LPARAM pointParam)
	{
		POINT pt = { GET_X_LPARAM(pointParam), GET_Y_LPARAM(pointParam) };
		MapWindowPoints(hwnd, GetHWND(), &pt, 1);
		return pt;
	};

	switch (msg)
	{
		HANDLE_MSG(hwnd, WM_MOUSEWHEEL, OnMouseWheel);

	case WM_LBUTTONDOWN:
		// Selection and capture are handled here. The message is swallowed so that the control
		// doesn't capture the mouse itself (capture must stay on the container for tab dragging).
		OnLeftButtonDown(toContainerPoint(lParam));
		return 0;

	case WM_LBUTTONUP:
		OnLeftButtonUp(toContainerPoint(lParam));
		break;

	case WM_MOUSEMOVE:
		OnMouseMove(toContainerPoint(lParam));
		break;

	case WM_LBUTTONDBLCLK:
		OnLeftButtonDoubleClick(toContainerPoint(lParam), static_cast<UINT>(wParam));
		break;

	case WM_MBUTTONDOWN:
		OnMiddleButtonDown(toContainerPoint(lParam), static_cast<UINT>(wParam));
		return 0;

	case WM_MBUTTONUP:
		OnMiddleButtonUp(toContainerPoint(lParam), static_cast<UINT>(wParam));
		break;

	case WM_RBUTTONUP:
		OnRightButtonUp(toContainerPoint(lParam), static_cast<UINT>(wParam));
		break;

	case WM_ERASEBKGND:
		return 1;

	case WM_PAINT:
		OnRowPaint(hwnd);
		return 0;
	}

	return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT TabView::ParentWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
	switch (msg)
	{
		HANDLE_MSG(hwnd, WM_MOUSEWHEEL, OnMouseWheel);
	}

	return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void TabView::OnMouseWheel(HWND hwnd, int xPos, int yPos, int delta, UINT keys)
{
	UNREFERENCED_PARAMETER(hwnd);
	UNREFERENCED_PARAMETER(xPos);
	UNREFERENCED_PARAMETER(yPos);
	UNREFERENCED_PARAMETER(keys);

	auto scrollDirection = delta > 0 ? ScrollDirection::Left : ScrollDirection::Right;

	for (int i = 0; i < std::abs(delta / WHEEL_DELTA); i++)
	{
		Scroll(scrollDirection);
	}
}

void TabView::Scroll(ScrollDirection direction)
{
	UNREFERENCED_PARAMETER(direction);

	// Rows are always laid out so that every tab fits, so there's nothing to scroll.
}

bool TabView::OnLeftButtonDown(const POINT &pt)
{
	auto index = MaybeGetIndexOfTabAtPoint(pt);

	if (!index)
	{
		return false;
	}

	DCHECK(!m_leftButtonDownPoint);
	DCHECK(!m_tabDragState);

	SetCapture(GetHWND());

	m_leftButtonDownPoint = pt;

	SelectTabAtIndex(*index);

	return false;
}

void TabView::OnLeftButtonUp(const POINT &pt)
{
	UNREFERENCED_PARAMETER(pt);

	ReleaseCapture();
}

void TabView::OnMouseMove(const POINT &pt)
{
	// This ensures that WM_MOUSELEAVE messages are dispatched, which is important for keeping track
	// of which close button (if any) is hot.
	TRACKMOUSEEVENT trackEvent = {};
	trackEvent.cbSize = sizeof(trackEvent);
	trackEvent.dwFlags = TME_LEAVE;
	trackEvent.hwndTrack = GetHWND();
	auto res = TrackMouseEvent(&trackEvent);
	CHECK(res);

	UpdateHotItemDetails(pt);
	MaybeStartTabDrag(pt);

	if (m_tabDragState)
	{
		UpdateTabDrag(pt);
	}
}

void TabView::UpdateHotItemDetails(const POINT &pt)
{
	auto hotItemIndex = MaybeGetIndexOfTabAtPoint(pt);

	if (hotItemIndex == m_hotItemIndex)
	{
		return;
	}

	m_hotItemIndex = hotItemIndex;
	InvalidateRows();
}

void TabView::MaybeStartTabDrag(const POINT &pt)
{
	if (!m_leftButtonDownPoint)
	{
		return;
	}

	auto &dpiCompat = DpiCompatibility::GetInstance();
	UINT dpi = dpiCompat.GetDpiForWindow(GetHWND());

	RECT rect = { m_leftButtonDownPoint->x, m_leftButtonDownPoint->y, m_leftButtonDownPoint->x,
		m_leftButtonDownPoint->y };
	InflateRect(&rect, dpiCompat.GetSystemMetricsForDpi(SM_CXDRAG, dpi),
		dpiCompat.GetSystemMetricsForDpi(SM_CYDRAG, dpi));

	if (PtInRect(&rect, pt))
	{
		return;
	}

	m_leftButtonDownPoint.reset();

	DCHECK(!m_tabDragState);
	m_tabDragState = { TabDragAnchor::None };
}

void TabView::UpdateTabDrag(const POINT &pt)
{
	// The tab being dragged will always be the selected tab.
	int draggedTabIndex = GetSelectedIndex();

	if (MaybeGetIndexOfTabAtPoint(pt) == draggedTabIndex)
	{
		m_tabDragState->anchor = TabDragAnchor::None;
		return;
	}

	auto tabBounds = GetTabBoundsForDrag(draggedTabIndex, m_tabDragState->anchor);

	int targetIndex = draggedTabIndex;

	if (pt.x < tabBounds.left)
	{
		targetIndex--;
	}
	else if (pt.x > tabBounds.right)
	{
		targetIndex++;
	}

	if (!IsValidIndex(targetIndex) || targetIndex == draggedTabIndex)
	{
		return;
	}

	if (targetIndex < draggedTabIndex)
	{
		m_tabDragState->anchor = TabDragAnchor::Right;
	}
	else
	{
		m_tabDragState->anchor = TabDragAnchor::Left;
	}

	std::swap(m_tabs[draggedTabIndex], m_tabs[targetIndex]);

	if (m_selectedIndex)
	{
		if (*m_selectedIndex == draggedTabIndex)
		{
			m_selectedIndex = targetIndex;
		}
		else if (*m_selectedIndex == targetIndex)
		{
			m_selectedIndex = draggedTabIndex;
		}
	}

	RebuildRows();

	if (m_delegate)
	{
		m_delegate->OnTabMoved(draggedTabIndex, targetIndex);
	}
}

TabView::TabDragBounds TabView::GetTabBoundsForDrag(int tabIndex, TabDragAnchor anchor) const
{
	RECT tabRect = GetTabRect(tabIndex);
	TabDragBounds tabBounds = { tabRect.left, tabRect.right };

	if (anchor == TabDragAnchor::Left && IsValidIndex(tabIndex - 1))
	{
		RECT previousTabRect = GetTabRect(tabIndex - 1);
		tabBounds.left = previousTabRect.left + GetRectWidth(&tabRect);
	}
	else if (anchor == TabDragAnchor::Right && IsValidIndex(tabIndex + 1))
	{
		RECT nextTabRect = GetTabRect(tabIndex + 1);
		tabBounds.right = nextTabRect.right - GetRectWidth(&tabRect);
	}

	return tabBounds;
}

void TabView::OnCaptureChanged(HWND target)
{
	if (target != GetHWND())
	{
		m_leftButtonDownPoint.reset();
		m_tabDragState.reset();
		m_middleClickItemIndex.reset();
	}
}

void TabView::OnLeftButtonDoubleClick(const POINT &pt, UINT keysDown)
{
	auto index = MaybeGetIndexOfTabAtPoint(pt);

	if (!index)
	{
		return;
	}

	POINT ptScreen = pt;
	auto res = ClientToScreen(GetHWND(), &ptScreen);
	CHECK(res);

	auto *tabItem = GetTabAtIndex(*index);
	tabItem->OnDoubleClicked(
		{ ptScreen, WI_IsFlagSet(keysDown, MK_SHIFT), WI_IsFlagSet(keysDown, MK_CONTROL) });
}

void TabView::OnMiddleButtonDown(const POINT &pt, UINT keysDown)
{
	UNREFERENCED_PARAMETER(keysDown);

	auto index = MaybeGetIndexOfTabAtPoint(pt);

	if (!index)
	{
		return;
	}

	SetCapture(GetHWND());

	m_middleClickItemIndex = *index;
}

void TabView::OnMiddleButtonUp(const POINT &pt, UINT keysDown)
{
	if (!m_middleClickItemIndex)
	{
		return;
	}

	auto releaseCapture = wil::scope_exit([] { ReleaseCapture(); });

	auto index = MaybeGetIndexOfTabAtPoint(pt);

	if (!index || *index != *m_middleClickItemIndex)
	{
		return;
	}

	POINT ptScreen = pt;
	auto res = ClientToScreen(GetHWND(), &ptScreen);
	CHECK(res);

	auto *tabItem = GetTabAtIndex(*index);
	tabItem->OnMiddleClicked(
		{ ptScreen, WI_IsFlagSet(keysDown, MK_SHIFT), WI_IsFlagSet(keysDown, MK_CONTROL) });
}

void TabView::OnRightButtonUp(const POINT &pt, UINT keysDown)
{
	auto index = MaybeGetIndexOfTabAtPoint(pt);

	if (!index)
	{
		return;
	}

	POINT ptScreen = pt;
	auto res = ClientToScreen(GetHWND(), &ptScreen);
	CHECK(res);

	auto *tabItem = GetTabAtIndex(*index);
	tabItem->OnRightClicked(
		{ ptScreen, WI_IsFlagSet(keysDown, MK_SHIFT), WI_IsFlagSet(keysDown, MK_CONTROL) });
}

void TabView::UpdateDpiDependentResources()
{
	auto &dpiCompat = DpiCompatibility::GetInstance();
	UINT dpi = dpiCompat.GetDpiForWindow(GetHWND());

	m_horizontalPadding = dpiCompat.GetSystemMetricsForDpi(SM_CXEDGE, dpi) * 3;
	DCHECK_NE(m_horizontalPadding, 0);

	m_verticalPadding = dpiCompat.GetSystemMetricsForDpi(SM_CYEDGE, dpi) * 3 / 2;
	DCHECK_NE(m_verticalPadding, 0);

	// The control applies the padding three times, which matches the custom layout drawn below:
	//
	// padding | icon | padding | text | padding
	for (auto &row : m_rows)
	{
		TabCtrl_SetPadding(row.hwnd, m_horizontalPadding, m_verticalPadding);
	}
}

void TabView::OnPaint()
{
	DoubleBufferedPaint doubleBufferedPaint(GetHWND());
	RECT paintRect = doubleBufferedPaint.GetPaintRect();
	DrawThemeParentBackground(GetHWND(), doubleBufferedPaint.GetMemoryDC(), &paintRect);
}

void TabView::OnRowPaint(HWND rowHwnd)
{
	int rowIndex = RowIndexForHwnd(rowHwnd);

	DoubleBufferedPaint doubleBufferedPaint(rowHwnd);
	RECT paintRect = doubleBufferedPaint.GetPaintRect();
	PaintInternal(doubleBufferedPaint.GetMemoryDC(), paintRect, rowHwnd, rowIndex * m_rowHeight,
		rowIndex == static_cast<int>(m_rows.size()) - 1);
}

void TabView::Paint(HDC hdc, const RECT &paintRect)
{
	PaintInternal(hdc, paintRect, GetHWND(), 0, true);
}

void TabView::PaintInternal(HDC hdc, const RECT &paintRect, HWND backgroundSource, int originY,
	bool drawBottomBorder)
{
	// Fill in the background from the parent control. This is what the control does normally.
	HRESULT hr = DrawThemeParentBackground(backgroundSource, hdc, &paintRect);
	DCHECK(SUCCEEDED(hr));

	auto *colorProvider = m_themeManager->GetCurrentColorProvider();

	if (drawBottomBorder)
	{
		RECT bottomBorderRect = { paintRect.left, paintRect.bottom - 2, paintRect.right,
			paintRect.bottom - 1 };
		int frameRes = FrameRect(hdc, &bottomBorderRect, colorProvider->GetBorderBrush());
		DCHECK_NE(frameRes, 0);

		RECT bottomEdgeRect = { paintRect.left, paintRect.bottom - 1, paintRect.right,
			paintRect.bottom };
		frameRes = FrameRect(hdc, &bottomEdgeRect, colorProvider->GetSelectedItemBackgroundBrush());
		DCHECK_NE(frameRes, 0);
	}

	int modeRes = SetBkMode(hdc, TRANSPARENT);
	DCHECK_NE(modeRes, 0);

	auto font = reinterpret_cast<HFONT>(SendMessage(backgroundSource, WM_GETFONT, 0, 0));
	wil::unique_select_object selectFont;

	if (font)
	{
		selectFont = wil::SelectObject(hdc, font);
	}

	ScopedDCState dcState(hdc);
	DCHECK(dcState.IsValid());

	int numTabs = GetNumTabs();

	for (int i = 0; i < numTabs; i++)
	{
		DrawTab(hdc, i, originY);
	}
}

void TabView::DrawTab(HDC hdc, int index, int originY)
{
	bool isHot = (m_hotItemIndex && index == *m_hotItemIndex);
	bool isSelected = (m_selectedIndex && index == *m_selectedIndex);

	const auto *row = RowForIndex(index);
	bool isLastRow = (row == &m_rows.back());

	auto itemRect = GetTabRect(index);
	OffsetRect(&itemRect, 0, -originY);
	RECT backgroundRect = itemRect;

	if (isSelected && isLastRow)
	{
		// There's a bottom border drawn directly underneath the tabs. The background for the
		// selected tab is drawn over that border.
		backgroundRect.bottom += 1;
	}

	auto *colorProvider = m_themeManager->GetCurrentColorProvider();

	auto backgroundBrush = isSelected ? colorProvider->GetSelectedItemBackgroundBrush()
		: isHot                       ? colorProvider->GetHotItemBackgroundBrush()
									  : colorProvider->GetTabBackgroundBrush();
	int res = FillRect(hdc, &backgroundRect, backgroundBrush);
	DCHECK_NE(res, 0);

	Gdiplus::Graphics graphics(hdc);
	Gdiplus::Color borderColor;
	borderColor.SetFromCOLORREF(colorProvider->GetBorderColor());
	Gdiplus::Pen borderPen(borderColor);
	Gdiplus::Status status;

	// The first tab in a row needs its left border drawn here.
	bool isFirstInRow = (index == row->startIndex);

	if (isFirstInRow)
	{
		status = graphics.DrawLine(&borderPen, static_cast<int>(itemRect.left), itemRect.top,
			itemRect.left, itemRect.bottom);
		DCHECK_EQ(status, Gdiplus::Ok);
	}

	status = graphics.DrawLine(&borderPen, static_cast<int>(itemRect.right) - 1, itemRect.top,
		itemRect.right - 1, itemRect.bottom);
	DCHECK_EQ(status, Gdiplus::Ok);

	status = graphics.DrawLine(&borderPen, static_cast<int>(itemRect.left), itemRect.top,
		itemRect.right - 1, itemRect.top);
	DCHECK_EQ(status, Gdiplus::Ok);

	auto layout = GetTabContentLayout(index);
	OffsetRect(&layout.icon, 0, -originY);
	OffsetRect(&layout.text, 0, -originY);

	if (m_imageList)
	{
		TCITEM tcItem = {};
		tcItem.mask = TCIF_IMAGE;
		auto getItemRes = TabCtrl_GetItem(row->hwnd, index - row->startIndex, &tcItem);
		CHECK(getItemRes);

		if (tcItem.iImage != -1)
		{
			auto drawRes = ImageList_Draw(m_imageList, tcItem.iImage, hdc, layout.icon.left,
				layout.icon.top, ILD_NORMAL);
			DCHECK(drawRes);
		}
	}

	auto colorRes = SetTextColor(hdc,
		isSelected ? colorProvider->GetTextColor() : colorProvider->GetBackgroundTextColor());
	DCHECK_NE(colorRes, CLR_INVALID);

	auto text = m_tabs[index]->GetText();
	res = DrawText(hdc, text.c_str(), -1, &layout.text, DT_VCENTER | DT_SINGLELINE);
	DCHECK_NE(res, 0);
}

TabView::TabContentLayout TabView::GetTabContentLayout(int index) const
{
	auto itemRect = GetTabRect(index);
	InflateRect(&itemRect, -m_horizontalPadding, 0);

	HorizontalLayout row(itemRect);
	TabContentLayout layout = {};

	if (MaybeGetTabIconIndex(index))
	{
		int iconWidth;
		int iconHeight;
		auto res = ImageList_GetIconSize(m_imageList, &iconWidth, &iconHeight);
		CHECK(res);

		layout.icon = CenterVertically(row.TakeLeft(iconWidth), iconHeight);
		row.TakeLeft(m_horizontalPadding);
	}

	layout.text = row.Remaining();
	return layout;
}

void TabView::OnGetDispInfo(NMTTDISPINFO *dispInfo, int globalIndex)
{
	static wchar_t tabToolTip[512];

	auto *tabItem = GetTabAtIndex(globalIndex);
	auto tooltip = tabItem->GetTooltipText();
	StringCchCopy(tabToolTip, std::size(tabToolTip), tooltip.c_str());

	dispInfo->lpszText = tabToolTip;
}

void TabView::OnSelectionChanged()
{
	if (m_delegate)
	{
		m_delegate->OnSelectionChanged();
	}
}

bool TabView::IsValidIndex(int index) const
{
	return index >= 0 && index < GetNumTabs();
}

int TabView::GetNumTabs() const
{
	return static_cast<int>(m_tabs.size());
}

RECT TabView::GetTabRect(int index) const
{
	const auto *row = RowForIndex(index);

	RECT tabRect;
	auto res = TabCtrl_GetItemRect(row->hwnd, index - row->startIndex, &tabRect);
	CHECK(res);

	int rowIndex = static_cast<int>(row - m_rows.data());
	OffsetRect(&tabRect, 0, rowIndex * m_rowHeight);
	return tabRect;
}

std::optional<int> TabView::MaybeGetIndexOfTabAtPoint(const POINT &pt) const
{
	if (m_rowHeight <= 0 || pt.y < 0)
	{
		return std::nullopt;
	}

	int rowIndex = pt.y / m_rowHeight;

	if (rowIndex >= static_cast<int>(m_rows.size()))
	{
		return std::nullopt;
	}

	const auto &row = m_rows[rowIndex];

	TCHITTESTINFO hitTestInfo = {};
	hitTestInfo.pt = { pt.x, pt.y - rowIndex * m_rowHeight };
	int localIndex = TabCtrl_HitTest(row.hwnd, &hitTestInfo);

	if (localIndex < 0 || localIndex >= row.numTabs)
	{
		return std::nullopt;
	}

	return row.startIndex + localIndex;
}

void TabView::OnFontUpdated()
{
	auto font = SendMessage(GetHWND(), WM_GETFONT, 0, 0);

	for (auto &row : m_rows)
	{
		SendMessage(row.hwnd, WM_SETFONT, font, TRUE);
	}

	RebuildRows();
	sizeUpdatedSignal.m_signal();
}