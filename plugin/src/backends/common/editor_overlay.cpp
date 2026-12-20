#include "editor_overlay.h"
#include "ScintillaMessages.h"
#include "editor_text.h"
#include <algorithm>
EditorArea MeasureEditor(HWND hEditor, HWND hBar)
{
    using namespace Scintilla;
    EditorText sEditor(hEditor);
    RECT       sClient{};
    if (!GetClientRect(hEditor, &sClient))
        return {};
    POINT sOrigin{};
    ClientToScreen(hEditor, &sOrigin);
    RECT sBar{};
    if (hBar && IsWindowVisible(hBar) && GetWindowRect(hBar, &sBar))
        sClient.bottom = std::min(sClient.bottom, sBar.top - sOrigin.y);
    int        nLeft    = static_cast<int>(sEditor.Send(GETMARGINLEFT));
    const auto nMargins = sEditor.Send(GETMARGINS);
    for (LRESULT i = 0; i < nMargins; ++i)
        nLeft += static_cast<int>(sEditor.Send(GETMARGINWIDTHN, i));
    EditorArea sView;
    sView.nLeft       = nLeft;
    sView.nX          = sOrigin.x + nLeft;
    sView.nY          = sOrigin.y;
    sView.nWidth      = sClient.right - nLeft - static_cast<int>(sEditor.Send(GETMARGINRIGHT));
    sView.nHeight     = sClient.bottom;
    sView.nLineHeight = static_cast<int>(sEditor.Send(TEXTHEIGHT, 0));
    sView.nCellWidth =
        std::max(1, static_cast<int>(sEditor.Send(TEXTWIDTH, STYLE_DEFAULT, reinterpret_cast<LPARAM>("M"))));
    sView.nBackground = static_cast<COLORREF>(sEditor.Send(STYLEGETBACK, STYLE_DEFAULT));
    if (sView.nLineHeight <= 0 || sView.nWidth <= 0 || sView.nHeight <= 0)
        return {};
    return sView;
}
void EditorOverlay::Clear()
{
    if (m_hOverlay)
        DestroyWindow(m_hOverlay);
    m_hOverlay = nullptr;
}

bool EditorOverlay::Show(
    HWND hEditor, const EditorArea &sView, const wchar_t *pTitle, const std::function<void(HDC, DWORD *)> &paint)
{
    if (!m_hOverlay)
        m_hOverlay = CreateWindowExW(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", pTitle, WS_POPUP, 0, 0,
            0, 0, GetAncestor(hEditor, GA_ROOT), nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!m_hOverlay)
        return false;
    HDC hDC = CreateCompatibleDC(nullptr);
    if (!hDC)
        return false;
    BITMAPINFO sInfo{};
    sInfo.bmiHeader.biSize     = sizeof(BITMAPINFOHEADER);
    sInfo.bmiHeader.biWidth    = sView.nWidth;
    sInfo.bmiHeader.biHeight   = -sView.nHeight;
    sInfo.bmiHeader.biPlanes   = 1;
    sInfo.bmiHeader.biBitCount = 32;
    void   *pBits              = nullptr;
    HBITMAP hBitmap            = CreateDIBSection(hDC, &sInfo, DIB_RGB_COLORS, &pBits, nullptr, 0);
    if (!hBitmap)
    {
        DeleteDC(hDC);
        return false;
    }
    auto hOldBitmap = SelectObject(hDC, hBitmap);
    paint(hDC, static_cast<DWORD *>(pBits));
    POINT         sOrigin{}, sPosition{sView.nX, sView.nY};
    SIZE          sSize{sView.nWidth, sView.nHeight};
    BLENDFUNCTION sBlend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    const bool bOk = UpdateLayeredWindow(m_hOverlay, nullptr, &sPosition, &sSize, hDC, &sOrigin, 0, &sBlend, ULW_ALPHA);
    SelectObject(hDC, hOldBitmap);
    DeleteObject(hBitmap);
    DeleteDC(hDC);
    if (bOk)
        ShowWindow(m_hOverlay, SW_SHOWNOACTIVATE);
    return bOk;
}
