#include "ScintillaMessages.h"
#include "VimMotions.h"
#include <iostream>
#include <string>
#include <windows.h>
namespace
{
void Pump(unsigned nMs)
{
    const auto nEnd = GetTickCount64() + nMs;
    do
    {
        MSG sMessage;
        while (PeekMessageW(&sMessage, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&sMessage);
            DispatchMessageW(&sMessage);
        }
        Sleep(1);
    } while (GetTickCount64() < nEnd);
}
HWND Overlay() { return FindWindowW(L"Static", L"VimPad++ EasyMotion"); }
} // namespace
int main()
{
    auto hPlugin = LoadLibraryW(L"VimMotions.dll");
    if (!hPlugin || !LoadLibraryW(L"Scintilla.dll"))
        return 2;
    const auto pInstall   = reinterpret_cast<InstallVimFn>(GetProcAddress(hPlugin, "InstallVim"));
    const auto pUninstall = reinterpret_cast<UninstallVimFn>(GetProcAddress(hPlugin, "UninstallVim"));
    auto       hHost      = CreateWindowW(
        L"STATIC", L"EasyMotion test", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 0, 0, 670, 530, nullptr, nullptr,
        GetModuleHandleW(nullptr), nullptr);
    auto hEditor = CreateWindowW(
        L"Scintilla", L"", WS_CHILD | WS_VISIBLE, 0, 0, 640, 460, hHost, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!pInstall || !pUninstall || !hEditor)
        return 2;
    auto send = [&](UINT nMessage, WPARAM w = 0, LPARAM l = 0) { return SendMessageW(hEditor, nMessage, w, l); };
    auto keys = [&](std::string sKeys)
    {
        for (char ch : sKeys)
            send(WM_CHAR, ch);
    };
    const std::string sText = "top next\r\n  \r\n\tfirst\r\nhidden\r\n  second\r\nlast";
    send(Scintilla::SETTEXT, 0, reinterpret_cast<LPARAM>(sText.c_str()));
    send(Scintilla::SETSEL);
    send(2175 /* SCI_EMPTYUNDOBUFFER */);
    send(2014 /* SCI_SETSAVEPOINT */);
    send(2227 /* SCI_HIDELINES */, 3, 3);
    SetForegroundWindow(hHost);
    SetFocus(hEditor);
    if (!pInstall(hEditor))
        return 2;
    bool bOk   = true;
    auto check = [&](const char *pName, size_t nCaret, bool bVisible = false)
    {
        // Wait for the round trip, including the state sample after the
        // mapping returns. A fast machine may already show the old caret.
        const auto nDeadline = GetTickCount64() + 2000;
        Pump(150);
        while (GetTickCount64() < nDeadline && (send(Scintilla::GETCURRENTPOS) != static_cast<LRESULT>(nCaret) ||
                                                !!IsWindowVisible(Overlay()) != bVisible))
            Pump(15);
        const auto nActual  = send(Scintilla::GETCURRENTPOS);
        auto       hOverlay = Overlay();
        if (nActual != static_cast<LRESULT>(nCaret) || !!IsWindowVisible(hOverlay) != bVisible || GetFocus() != hEditor)
        {
            std::cerr << pName << " caret=" << nActual << " expected=" << nCaret
                      << " overlay=" << !!IsWindowVisible(hOverlay) << " focus=" << (GetFocus() == hEditor)
                      << std::endl;
            bOk = false;
        }
    };
    check("startup", 0);
    auto yankWindow = []() { return FindWindowW(L"Static", L"VimPad++ Yank"); };
    auto checkYank  = [&](int nRows, int nEnd = 0)
    {
        const auto nDeadline = GetTickCount64() + 1500;
        RECT       sBand{};
        // A previous flash can still be visible while the next yank is in flight.
        while (GetTickCount64() < nDeadline &&
               (!IsWindowVisible(yankWindow()) || !GetWindowRect(yankWindow(), &sBand) ||
                sBand.bottom - sBand.top != nRows * send(Scintilla::TEXTHEIGHT)))
            Pump(10);
        POINT sOrigin{};
        ClientToScreen(hEditor, &sOrigin);
        if (!GetWindowRect(yankWindow(), &sBand) ||
            (nEnd && (sBand.left != sOrigin.x + send(Scintilla::POINTXFROMPOSITION, 0, 0) ||
                      sBand.right != sOrigin.x + send(Scintilla::POINTXFROMPOSITION, 0, nEnd))) ||
            sBand.top != sOrigin.y || sBand.bottom - sBand.top != nRows * send(Scintilla::TEXTHEIGHT) ||
            GetFocus() != hEditor || send(Scintilla::GETCURRENTPOS) != 0 || send(Scintilla::GETANCHOR) != 0)
        {
            std::cerr << "Yank overlay expected " << nRows << " rows, got " << sBand.bottom - sBand.top << " pixels"
                      << std::endl;
            bOk = false;
        }
    };
    keys("2yy");
    checkYank(2);
    Pump(350);
    keys("yw");
    checkYank(1, 4);
    Pump(300);
    if (!IsWindowVisible(yankWindow()))
    {
        std::cerr << "repeat expired early" << std::endl;
        bOk = false;
    }
    const auto nExpiryDeadline = GetTickCount64() + 600;
    while (yankWindow() && GetTickCount64() < nExpiryDeadline)
        Pump(10);
    if (yankWindow())
    {
        std::cerr << "timeout did not expire" << std::endl;
        bOk = false;
    }
    keys("yy");
    checkYank(1);
    BYTE aKeyboard[256]{}, aCtrl[256]{};
    GetKeyboardState(aKeyboard);
    aCtrl[VK_CONTROL] = 0x80;
    SetKeyboardState(aCtrl);
    send(WM_KEYDOWN, 'J', 0x00240001);
    send(WM_CHAR, 10, 0x00240001);
    SetKeyboardState(aKeyboard);
    check("down", 0, true);
    if (yankWindow())
    {
        std::cerr << "EasyMotion did not replace yank" << std::endl;
        bOk = false;
    }
    keys("k");
    check("skip blank and hidden", sText.find("second"));
    keys("\vh");
    check("rapid up", sText.find("first"));
    keys("\n");
    check("cancel begin", sText.find("first"), true);
    keys("\x1b");
    check("cancel", sText.find("first"));
    keys("\n");
    check("mouse begin", sText.find("first"), true);
    send(WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(2, 2));
    send(WM_LBUTTONUP, 0, MAKELPARAM(2, 2));
    check("mouse cancel", sText.find("first"));
    keys("\n?");
    check("invalid", sText.find("first"));
    keys("\nhl");
    check("rapid label and motion", sText.find("second") + 1);
    keys("\n");
    check("last target", sText.find("second") + 1, true);
    SendMessageW(hEditor, WM_SIZE, SIZE_RESTORED, MAKELPARAM(640, 460));
    check("resize", sText.find("second") + 1);
    keys("h");
    check("normal input restored", sText.find("second"));
    keys("\nh");
    check("last line", sText.find("last"));
    keys("\n");
    check("empty", sText.find("last"));
    char aActual[128]{};
    send(Scintilla::GETTEXT, sizeof(aActual), reinterpret_cast<LPARAM>(aActual));
    bOk               = bOk && aActual == sText && !send(2159 /* SCI_GETMODIFY */) && !send(2174 /* SCI_CANUNDO */);
    bOk               = pUninstall(hEditor) && bOk;
    // Force exactly two double-key hints. Exercise a UTF-8 destination and
    // verify that Escape after a partial label leaves the next key alone.
    std::string sTall = "top";
    for (int i = 1; i <= 29; ++i)
        sTall += "\n  \xc3\xa9nd";
    const auto nHeight = static_cast<int>(send(Scintilla::TEXTHEIGHT, 0)) * 32;
    MoveWindow(hHost, 0, 0, 670, nHeight + 60, TRUE);
    MoveWindow(hEditor, 0, 0, 640, nHeight, TRUE);
    send(2037 /* SCI_SETCODEPAGE */, 65001);
    send(Scintilla::SETTEXT, 0, reinterpret_cast<LPARAM>(sTall.c_str()));
    send(Scintilla::SETSEL);
    // Let queued size and layout messages finish before starting a jump.
    // A real resize during the mapping deliberately cancels the overlay.
    Pump(150);
    bOk = send(Scintilla::LINESONSCREEN) >= 30 && bOk;
    if (!pInstall(hEditor))
        return 2;
    keys("\n;");
    check("narrow", 0, true);
    keys("\x1b");
    check("prefix escape", 0);
    keys("\n;k");
    check("two-key jump", sTall.rfind("\xc3\xa9"));
    keys("\v");
    check("focus begin", sTall.rfind("\xc3\xa9"), true);
    SetFocus(hHost);
    Pump(100);
    SetFocus(hEditor);
    check("focus loss", sTall.rfind("\xc3\xa9"));
    keys("\v");
    check("zoom begin", sTall.rfind("\xc3\xa9"), true);
    send(Scintilla::ZOOMIN);
    check("zoom", sTall.rfind("\xc3\xa9"));
    keys("\v");
    check("teardown begin", sTall.rfind("\xc3\xa9"), true);
    bOk = pUninstall(hEditor) && bOk;
    if (Overlay())
        bOk = false;
    // Wrapped display rows share a single logical target. Detaching the
    // document must also release the input wait before its next activation.
    const std::string sWrapped = "top\n" + std::string(200, 'a') + "\n  end";
    send(2268 /* SCI_SETWRAPMODE */, 2 /* SC_WRAP_CHAR */);
    send(Scintilla::SETTEXT, 0, reinterpret_cast<LPARAM>(sWrapped.c_str()));
    send(Scintilla::SETSEL);
    Pump(150);
    if (!pInstall(hEditor))
        return 2;
    bOk = send(2235 /* SCI_WRAPCOUNT */, 1) > 1 && bOk;
    keys("2yy");
    checkYank(1 + static_cast<int>(send(2235 /* SCI_WRAPCOUNT */, 1)));
    keys("\nk");
    check("wrapped line", sWrapped.find("end"));
    keys("\v");
    check("before switch", sWrapped.find("end"), true);
    const auto nFirst = send(Scintilla::GETDOCPOINTER);
    const auto nOther = send(Scintilla::CREATEDOCUMENT);
    send(Scintilla::SETDOCPOINTER, 0, nOther);
    keys("iY\x1b");
    check("other document", 0);
    const auto nInsertDeadline = GetTickCount64() + 1500;
    while (!send(Scintilla::GETLENGTH) && GetTickCount64() < nInsertDeadline)
        Pump(10);
    bOk = send(Scintilla::GETCHARAT, 0) == 'Y' && bOk;
    send(Scintilla::SETDOCPOINTER, 0, nFirst);
    keys("l");
    check("after switch", sWrapped.find("end") + 1);
    keys("gg0"); // Explicit column zero even when 'startofline' is disabled.
    check("return to top", 0);
    keys("yy");
    checkYank(1);
    keys("x");
    check("edit cancels flash", 0);
    const auto nEditDeadline = GetTickCount64() + 1500;
    while (send(Scintilla::GETCHARAT, 0) != 'o' && GetTickCount64() < nEditDeadline)
        Pump(10);
    if (send(Scintilla::GETCHARAT, 0) != 'o' || yankWindow())
    {
        std::cerr << "edit did not remove yank" << std::endl;
        bOk = false;
    }
    send(Scintilla::RELEASEDOCUMENT, 0, nOther);
    bOk = pUninstall(hEditor) && bOk;
    DestroyWindow(hHost);
    std::cout << (bOk ? "EasyMotion integration passed" : "EasyMotion integration failed") << std::endl;
    return bOk ? 0 : 1;
}
