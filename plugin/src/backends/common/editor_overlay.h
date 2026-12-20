#pragma once
#include <functional>
#include <windows.h>
struct EditorArea
{
    int      nX = 0, nY = 0, nLeft = 0, nWidth = 0, nHeight = 0, nLineHeight = 0, nCellWidth = 0;
    COLORREF nBackground = 0;

    bool operator==(const EditorArea &) const = default;
};
EditorArea MeasureEditor(HWND hEditor, HWND hBar);

class EditorOverlay
{
  public:
    EditorOverlay()                                 = default;
    EditorOverlay(const EditorOverlay &)            = delete;
    EditorOverlay &operator=(const EditorOverlay &) = delete;
    ~EditorOverlay() { Clear(); }
    void Clear();
    bool
    Show(HWND hEditor, const EditorArea &sView, const wchar_t *pTitle, const std::function<void(HDC, DWORD *)> &paint);

  private:
    HWND m_hOverlay = nullptr;
};
