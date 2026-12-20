#include "overlay.h"
#include <algorithm>
namespace EasyMotion
{
bool Overlay::Draw(HWND hEditor, const View &sView, const std::vector<Hint> &aHints)
{
    return Show(
        hEditor, sView, L"VimPad++ EasyMotion",
        [&](HDC hDC, DWORD *pPixels)
        {
            const auto nBack  = sView.nBackground;
            const bool bLight = GetRValue(nBack) + GetGValue(nBack) + GetBValue(nBack) > 380;
            // The dimmer is premultiplied BGRA. Labels get opaque backgrounds below.
            const auto nDim   = bLight ? 0x88888888u : 0x88000000u;

            std::fill_n(pPixels, static_cast<size_t>(sView.nWidth) * sView.nHeight, nDim);
            HFONT hFont = CreateFontW(
                -std::max(1, sView.nLineHeight * 4 / 5), sView.nCellWidth, 0, 0, FW_BOLD, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, FIXED_PITCH,
                L"Consolas");
            auto hOldFont = SelectObject(hDC, hFont ? static_cast<HGDIOBJ>(hFont) : GetStockObject(SYSTEM_FIXED_FONT));
            SetBkColor(hDC, nBack);
            SetTextColor(hDC, bLight ? RGB(196, 0, 0) : RGB(255, 60, 60));
            std::vector<RECT> aRects;
            for (const auto &sHint : aHints)
            {
                const auto &sTarget = sHint.sTarget;
                const int   nWidth  = std::min(sView.nWidth, static_cast<int>(sHint.sLabel.size()) * sView.nCellWidth);
                const int   nX      = std::min(sTarget.nX, sView.nWidth - nWidth);
                RECT        sCell{nX, sTarget.nY, nX + nWidth, sTarget.nY + sView.nLineHeight};
                aRects.push_back(sCell);
                ExtTextOutA(
                    hDC, nX, sTarget.nY, ETO_OPAQUE | ETO_CLIPPED, &sCell, sHint.sLabel.c_str(),
                    static_cast<UINT>(sHint.sLabel.size()), nullptr);
            }
            GdiFlush();
            for (const auto &sCell : aRects)
                for (auto y = sCell.top; y < sCell.bottom; ++y)
                    for (auto x = sCell.left; x < sCell.right; ++x)
                        pPixels[static_cast<size_t>(y) * sView.nWidth + x] |= 0xff000000u;
            SelectObject(hDC, hOldFont);

            if (hFont)
                DeleteObject(hFont);
        });
}
} // namespace EasyMotion
