#include "neovim_backend.h"
#include "ScintillaMessages.h"
#include "rpc_pipe.h"
// #include "../common/helpers.h" // Uncomment for the timing hooks below.

#include <algorithm>
#include <commctrl.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace
{
void ModuleAnchor() {}
} // namespace

void Backend_NVIM::CloseHandleAndReset(HANDLE &hHandle)
{
    if (hHandle && hHandle != INVALID_HANDLE_VALUE)
        CloseHandle(hHandle);
    hHandle = nullptr;
}
void Backend_NVIM::StopNeovimProcess()
{
    ClearYank();
    ClearJump(false);
    if (m_bScrollPastEnd)
    {
        (void)m_sEditor.Send(Scintilla::SETENDATLASTLINE, m_bOriginalEndAtLastLine);
        m_bScrollPastEnd = false;
    }
    if (m_sSession.nTimer)
        KillTimer(m_hWindow, m_sSession.nTimer);
    m_sSession.nTimer = 0;
    if (m_hCommandBar)
        DestroyWindow(m_hCommandBar);
    m_hCommandBar = nullptr;
    CloseHandleAndReset(m_sSession.hInput);
    if (m_sSession.hProcess)
    {
        if (WaitForSingleObject(m_sSession.hProcess, 1000) != WAIT_OBJECT_0)
        {
            TerminateProcess(m_sSession.hProcess, 1);
            WaitForSingleObject(m_sSession.hProcess, 1000);
        }
    }
    CloseHandleAndReset(m_sSession.hOutput);
    CloseHandleAndReset(m_sSession.hProcess);
}
void Backend_NVIM::AppendBigEndianBytes(std::string &sData, uint64_t nValue, int nBytes)
{
    for (int nShift = (nBytes - 1) * 8; nShift >= 0; nShift -= 8)
        sData.push_back(static_cast<char>(nValue >> nShift));
}
void Backend_NVIM::AppendMsgPackString(std::string &sData, const std::string &sValue)
{
    sData.push_back(static_cast<char>(0xdb));
    AppendBigEndianBytes(sData, sValue.size(), 4);
    sData += sValue;
}
bool Backend_NVIM::AppendMsgPackArrayHeader(std::string &sData, size_t nSize)
{
    return MsgPack::AppendArrayHeader(sData, nSize);
}
void Backend_NVIM::AppendMsgPackInteger(std::string &sData, int64_t nValue)
{
    sData.push_back(static_cast<char>(0xd3));
    AppendBigEndianBytes(sData, static_cast<uint64_t>(nValue), 8);
}
void Backend_NVIM::AppendMsgPackBoolean(std::string &sData, bool bValue)
{
    sData.push_back(static_cast<char>(bValue ? 0xc3 : 0xc2));
}
bool Backend_NVIM::SendRpc(
    const std::string &sMethod, const std::string &sArguments, unsigned &nId, bool bNotification, ULONGLONG nDeadline)
{
    if (!nDeadline)
        nDeadline = GetTickCount64() + 5000;
    std::string sRequest;
    sRequest.push_back(static_cast<char>(bNotification ? 0x93 : 0x94));
    sRequest.push_back(static_cast<char>(bNotification ? 2 : 0));
    if (!bNotification)
    {
        nId = ++m_sSession.nId;
        sRequest.push_back(static_cast<char>(0xce));
        AppendBigEndianBytes(sRequest, nId, 4);
    }
    AppendMsgPackString(sRequest, sMethod);
    sRequest += sArguments;
    return sRequest.size() <= MsgPack::MaxFrameBytes &&
           RpcPipe::Write(m_sSession.hInput, m_sSession.hProcess, sRequest, nDeadline);
}

bool Backend_NVIM::ReadRpcMessage(Value &sResponse, bool bWait, ULONGLONG nDeadline, bool &bReady)
{
    bReady = false;
    try
    {
        for (;;)
        {
            if (GetTickCount64() >= nDeadline)
                return !bWait;
            const auto eFrame = m_sSession.sIncomingFrame.Scan(m_sSession.sIncoming);
            if (eFrame == MsgPackFrame::Result::INVALID)
                return false;
            if (eFrame == MsgPackFrame::Result::COMPLETE)
            {
                const size_t     nSize = m_sSession.sIncomingFrame.Size();
                MsgPack::Decoder sDecoder(std::string_view(m_sSession.sIncoming).substr(0, nSize));
                if (!sDecoder.Decode(sResponse))
                    return false;
                m_sSession.sIncoming.erase(0, nSize);
                m_sSession.sIncomingFrame.Reset();
                if (sResponse.nType == 3 && !sResponse.aItems.empty() && sResponse.aItems[0].nType == 1 &&
                    sResponse.aItems[0].nInteger == 0)
                {
                    if (!HandleRequest(sResponse, bWait ? nDeadline : GetTickCount64() + 5000))
                        return false;
                    sResponse = Value{};
                    continue;
                }
                bReady = true;
                return true;
            }
            DWORD nAvailable = 0;
            if (!PeekNamedPipe(m_sSession.hOutput, nullptr, 0, nullptr, &nAvailable, nullptr))
                return false;
            if (!nAvailable)
            {
                if (m_sSession.hProcess && WaitForSingleObject(m_sSession.hProcess, 0) == WAIT_OBJECT_0)
                    return false;
                if (!bWait)
                    return true;
                Sleep(1);
                continue;
            }
            if (m_sSession.sIncoming.size() >= MsgPack::MaxFrameBytes)
                return false;
            char        aBuffer[4096];
            const DWORD nChunk = static_cast<DWORD>(std::min<size_t>(
                std::min<size_t>(nAvailable, sizeof(aBuffer)), MsgPack::MaxFrameBytes - m_sSession.sIncoming.size()));
            DWORD       nRead  = 0;
            if (!ReadFile(m_sSession.hOutput, aBuffer, nChunk, &nRead, nullptr) || !nRead)
                return false;
            m_sSession.sIncoming.append(aBuffer, nRead);
        }
    }
    catch (const std::bad_alloc &)
    {
        return false;
    }
    catch (const std::length_error &)
    {
        return false;
    }
}

void Backend_NVIM::ClearYank()
{
    m_sYank.nTick    = -1;
    m_sYank.nExpires = 0;
    m_sYank.sOverlay.Clear();
}

// Map only the viewport, even if the yank covers millions of document lines.
EditorArea Backend_NVIM::YankArea(std::vector<RECT> *pRows)
{
    auto sArea = MeasureEditor(m_hWindow, m_hCommandBar);
    if (!sArea.nLineHeight)
        return {};
    const auto nFirst = m_sEditor.Send(Scintilla::GETFIRSTVISIBLELINE);
    const auto nCount = m_sEditor.Send(Scintilla::GETLINECOUNT);
    int        nTop = -1, nBottom = 0, nLeft = sArea.nWidth, nRight = 0;
    auto       point = [&](UINT nMessage, LRESULT nPos) { return static_cast<int>(m_sEditor.Send(nMessage, 0, nPos)); };
    for (int y = 0; y < sArea.nHeight; y += sArea.nLineHeight)
    {
        const auto nLine = m_sEditor.Send(Scintilla::DOCLINEFROMVISIBLE, nFirst + y / sArea.nLineHeight);
        if (nLine < 0 || nLine >= nCount || nLine + 1 > m_sYank.nLast)
            break;
        if (nLine + 1 < m_sYank.nFirst)
            continue;
        int x = 0, nUntil = sArea.nWidth;
        if (m_sYank.nStart >= 0)
        {
            using namespace Scintilla;
            const auto nBase   = m_sEditor.Send(POSITIONFROMLINE, nLine);
            const auto nEol    = m_sEditor.Send(GETLINEENDPOSITION, nLine);
            const auto nStart  = m_sYank.bBlock                ? m_sEditor.Send(FINDCOLUMN, nLine, m_sYank.nStart)
                                 : nLine + 1 == m_sYank.nFirst ? std::min<LRESULT>(nEol, nBase + m_sYank.nStart)
                                                               : nBase;
            const auto nEnd    = m_sYank.bBlock               ? m_sEditor.Send(FINDCOLUMN, nLine, m_sYank.nEnd)
                                 : nLine + 1 == m_sYank.nLast ? std::min<LRESULT>(nEol, nBase + m_sYank.nEnd)
                                                              : nEol;
            const int  nStartY = point(POINTYFROMPOSITION, nStart);
            const int  nEndY   = point(POINTYFROMPOSITION, nEnd);
            if (y < nStartY || y > nEndY)
                continue;
            if (y == nStartY)
                x = std::max(0, point(POINTXFROMPOSITION, nStart) - sArea.nLeft);
            if (y == nEndY)
            {
                // Give a copied line break a cell, including on empty lines.
                const bool bNewline = !m_sYank.bBlock && nLine + 1 < m_sYank.nLast;
                nUntil =
                    std::min(nUntil, point(POINTXFROMPOSITION, nEnd) - sArea.nLeft + (bNewline ? sArea.nCellWidth : 0));
            }
            if (x >= nUntil || (m_sYank.bBlock && nStart >= nEnd))
                continue;
        }
        if (nTop < 0)
            nTop = y;
        nBottom = std::min(sArea.nHeight, y + sArea.nLineHeight);
        nLeft   = std::min(nLeft, x);
        nRight  = std::max(nRight, nUntil);
        if (pRows)
            pRows->push_back({x, y, nUntil, nBottom});
    }
    if (nTop < 0)
        return {};
    if (pRows)
        for (auto &sRow : *pRows)
            OffsetRect(&sRow, -nLeft, -nTop);
    sArea.nX += nLeft;
    sArea.nWidth = nRight - nLeft;
    sArea.nY += nTop;
    sArea.nHeight = nBottom - nTop;
    return sArea;
}

void Backend_NVIM::ShowYank()
{
    const auto nTick = std::exchange(m_sYank.nTick, -1);
    if (nTick != m_sSession.nSyncedChangedTick || m_sJump.nToken || GetFocus() != m_hWindow ||
        !IsWindowVisible(m_hWindow))
        return;
    std::vector<RECT> aRows;
    m_sYank.sArea     = YankArea(&aRows);
    const auto &sArea = m_sYank.sArea;
    if (!sArea.nHeight)
        return;
    // UpdateLayeredWindow expects premultiplied BGRA.
    const DWORD nAlpha = m_sYank.nColor >> 24;
    if (!nAlpha)
        return;
    const auto channel = [&](unsigned nShift) { return (((m_sYank.nColor >> nShift) & 255) * nAlpha / 255) << nShift; };
    const DWORD nPixel = (nAlpha << 24) | channel(16) | channel(8) | channel(0);
    if (m_sYank.sOverlay.Show(
            m_hWindow, sArea, L"VimPad++ Yank",
            [&](HDC, DWORD *pPixels)
            {
                std::fill_n(pPixels, static_cast<size_t>(sArea.nWidth) * sArea.nHeight, 0);
                for (const auto &sRow : aRows)
                    for (int y = sRow.top; y < sRow.bottom; ++y)
                        std::fill_n(
                            pPixels + static_cast<size_t>(y) * sArea.nWidth + sRow.left, sRow.right - sRow.left,
                            nPixel);
            }))
        m_sYank.nExpires = GetTickCount64() + m_sYank.nTimeout;
    else
        ClearYank();
}

void Backend_NVIM::ClearJump(bool bInterrupt)
{
    if (!m_sJump.nToken)
        return;
    m_sJump.nToken = 0;
    m_sJump.sMotion.Clear();
    m_sJump.sOverlay.Clear();
    m_sJump.sView = {};
    if (bInterrupt && !m_sSession.bFailed && !SendKey("<Esc>"))
        StopAndReportError(L"Could not cancel EasyMotion.");
}

bool Backend_NVIM::JumpValid()
{
    return m_sJump.nToken && GetFocus() == m_hWindow && IsWindowVisible(m_hWindow) &&
           !IsIconic(GetAncestor(m_hWindow, GA_ROOT)) &&
           m_sEditor.Send(Scintilla::GETDOCPOINTER) == m_sSession.nDocument &&
           m_sSession.nHostRevision == m_sJump.nRevision && m_sEditor.Caret() == m_sJump.nCaret &&
           EasyMotion::Collect(m_hWindow, m_hCommandBar, m_sJump.nRow, m_sJump.nDirection) == m_sJump.sView;
}

// Reverse requests run inside the pipe reader. Never call back into Neovim
// while building the response, or block the editor waiting for a label.
bool Backend_NVIM::HandleRequest(const Value &sRequest, ULONGLONG nDeadline)
{
    const auto &a = sRequest.aItems;
    if (a.size() != 4 || a[1].nType != 1 || a[2].nType != 2 || a[3].nType != 3)
        return false;
    const auto &sMethod = a[2].sString;
    const auto &aArgs   = a[3].aItems;
    std::string sReply("\x94\x01", 2);
    AppendMsgPackInteger(sReply, a[1].nInteger);
    std::string sResult;
    if (sMethod == "vimpad_jump_begin")
    {
        if (!m_sJump.nToken && !m_bMouseSelecting && !m_sSession.nCaretId && m_sSession.nTimer &&
            GetFocus() == m_hWindow && IsWindowVisible(m_hWindow) && aArgs.size() == 5 &&
            std::all_of(aArgs.begin(), aArgs.end(), [](const Value &v) { return v.nType == 1; }) &&
            (aArgs[0].nInteger == 1 || aArgs[0].nInteger == -1) && aArgs[1].nInteger == m_sSession.nPinnedBuffer &&
            aArgs[2].nInteger == m_sSession.nSyncedChangedTick && !HostChanged())
        {
            const auto nCaret = m_sEditor.Caret();
            if (aArgs[3].nInteger == m_sEditor.Send(Scintilla::LINEFROMPOSITION, nCaret) + 1 &&
                aArgs[4].nInteger == nCaret - m_sEditor.LineStart(nCaret))
            {
                ClearYank();
                m_sJump.nRow       = aArgs[3].nInteger;
                m_sJump.nDirection = static_cast<int>(aArgs[0].nInteger);
                m_sJump.nRevision  = m_sSession.nHostRevision;
                m_sJump.nCaret     = nCaret;
                m_sJump.sView      = EasyMotion::Collect(m_hWindow, m_hCommandBar, m_sJump.nRow, m_sJump.nDirection);
                m_sJump.sMotion.Begin(m_sJump.sView.aTargets);
                m_sJump.nToken = ++m_nNextToken;
                if (!m_sJump.sMotion.Hints().empty() &&
                    m_sJump.sOverlay.Draw(m_hWindow, m_sJump.sView, m_sJump.sMotion.Hints()))
                    AppendMsgPackInteger(sResult, m_sJump.nToken);
                else
                    ClearJump(false);
            }
        }
        sReply.push_back(static_cast<char>(0xc0));
    }
    else if (sMethod == "vimpad_jump_key")
    {
        if (m_sJump.nToken && aArgs.size() == 2 && aArgs[0].nType == 1 && aArgs[0].nInteger == m_sJump.nToken)
        {
            EasyMotion::Target sTarget{};
            auto               eResult = EasyMotion::Result::CANCELLED;
            if (aArgs[1].nType == 2 && JumpValid() && !HostChanged())
                eResult = m_sJump.sMotion.Key(aArgs[1].sString, sTarget);
            if (eResult == EasyMotion::Result::PENDING &&
                m_sJump.sOverlay.Draw(m_hWindow, m_sJump.sView, m_sJump.sMotion.Hints()))
                AppendMsgPackArrayHeader(sResult, 0);
            else
            {
                ClearJump(false);
                if (eResult == EasyMotion::Result::SELECTED)
                {
                    AppendMsgPackArrayHeader(sResult, 2);
                    AppendMsgPackInteger(sResult, sTarget.nRow);
                    AppendMsgPackInteger(sResult, sTarget.nColumn);
                }
            }
        }
        sReply.push_back(static_cast<char>(0xc0));
    }
    else
        AppendMsgPackString(sReply, "Unsupported VimPad++ request");
    if (sResult.empty())
        AppendMsgPackBoolean(sResult, false);
    sReply += sResult;
    return RpcPipe::Write(m_sSession.hInput, m_sSession.hProcess, sReply, nDeadline);
}

bool Backend_NVIM::CallRpcAndWait(const std::string &sMethod, const std::string &sArguments, Value &sResult)
{
    const ULONGLONG nDeadline = GetTickCount64() + 5000;
    unsigned        nId       = 0;
    if (!SendRpc(sMethod, sArguments, nId, false, nDeadline))
        return false;
    for (;;)
    {
        Value sResponse;
        bool  bReady = false;
        if (!ReadRpcMessage(sResponse, true, nDeadline, bReady) || !bReady || sResponse.nType != 3 ||
            sResponse.aItems.empty())
            return false;
        if (sResponse.aItems[0].nInteger == 2)
        {
            if (!HandleNotification(sResponse))
                return false;
            continue;
        }
        if (sResponse.aItems.size() != 4 || sResponse.aItems[0].nInteger != 1 || sResponse.aItems[1].nInteger != nId ||
            sResponse.aItems[2].nType != 0)
            return false;
        sResult = std::move(sResponse.aItems[3]);
        return true;
    }
}
bool Backend_NVIM::AttachUi()
{
    std::string sArgs;
    AppendMsgPackArrayHeader(sArgs, 3);
    AppendMsgPackInteger(sArgs, 80);
    AppendMsgPackInteger(sArgs, 24);
    sArgs.push_back(static_cast<char>(0x81));
    AppendMsgPackString(sArgs, "ext_messages");
    AppendMsgPackBoolean(sArgs, true);
    Value sResult;
    return CallRpcAndWait("nvim_ui_attach", sArgs, sResult);
}
void Backend_NVIM::PositionCommandBar()
{
    if (!m_hCommandBar)
        return;
    RECT sRect{};
    if (GetClientRect(m_hWindow, &sRect))
    {
        int nHeight = 24;
        SetWindowPos(
            m_hCommandBar, HWND_TOP, 0, std::max(0L, sRect.bottom - nHeight), sRect.right, nHeight, SWP_NOACTIVATE);
    }
}
void Backend_NVIM::UpdateCommandBar()
{
    if (!m_hCommandBar)
        return;
    std::string sText;
    if (m_bCommandVisible)
    {
        size_t nPosition = std::min(m_nCommandPosition, m_sCommandText.size());
        sText = m_sCommandPrefix + m_sCommandText.substr(0, nPosition) + "|" + m_sCommandText.substr(nPosition);
    }
    else
        sText = m_sMessage;
    if (sText.empty())
    {
        ShowWindow(m_hCommandBar, SW_HIDE);
        if (m_bScrollPastEnd)
        {
            (void)m_sEditor.Send(Scintilla::SETENDATLASTLINE, m_bOriginalEndAtLastLine);
            m_bScrollPastEnd = false;
        }
        EnsureCaretVisible();
        return;
    }
    std::replace(sText.begin(), sText.end(), '\n', ' ');
    int nLength = MultiByteToWideChar(CP_UTF8, 0, sText.data(), static_cast<int>(sText.size()), nullptr, 0);
    if (nLength <= 0)
        return;
    std::wstring sWide(static_cast<size_t>(nLength), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, sText.data(), static_cast<int>(sText.size()), sWide.data(), nLength);
    SetWindowTextW(m_hCommandBar, sWide.c_str());
    PositionCommandBar();
    ShowWindow(m_hCommandBar, SW_SHOWNOACTIVATE);
    EnsureCaretVisible();
}
void Backend_NVIM::EnsureCaretVisible()
{
    if (!m_hCommandBar || m_sEditor.Send(Scintilla::GETDOCPOINTER) != m_sSession.nDocument ||
        !IsWindowVisible(m_hWindow))
        return;
    RECT sUsable{};
    if (!GetClientRect(m_hWindow, &sUsable))
        return;
    if (IsWindowVisible(m_hCommandBar))
    {
        RECT sBar{};
        RECT sOverlap{};
        if (GetWindowRect(m_hCommandBar, &sBar))
        {
            MapWindowPoints(HWND_DESKTOP, m_hWindow, reinterpret_cast<POINT *>(&sBar), 2);
            if (IntersectRect(&sOverlap, &sUsable, &sBar))
            {
                sUsable.bottom = sOverlap.top;
                // Allow the last document row to move above the overlay too.
                if (!m_bScrollPastEnd)
                {
                    m_bOriginalEndAtLastLine = m_sEditor.Send(Scintilla::GETENDATLASTLINE) != 0;
                    (void)m_sEditor.Send(Scintilla::SETENDATLASTLINE, false);
                    m_bScrollPastEnd = true;
                }
            }
        }
    }
    const LRESULT nCaret  = m_sEditor.Caret();
    const LRESULT nLine   = m_sEditor.Send(Scintilla::LINEFROMPOSITION, nCaret);
    const LRESULT nHeight = m_sEditor.Send(Scintilla::TEXTHEIGHT, nLine);
    // No scroll position can fit a complete row in a smaller text area.
    if (nHeight <= 0 || sUsable.bottom - sUsable.top < nHeight)
        return;
    if (!m_sEditor.Send(Scintilla::GETLINEVISIBLE, nLine))
        (void)m_sEditor.Send(Scintilla::ENSUREVISIBLE, nLine);
    // Query the caret itself, rather than the start of its document line:
    // a wrapped line can occupy several display rows.
    const LRESULT nY    = m_sEditor.Send(Scintilla::POINTYFROMPOSITION, 0, nCaret);
    LRESULT       nRows = 0;
    if (nY < sUsable.top)
        nRows = -((sUsable.top - nY + nHeight - 1) / nHeight);
    else if (nY + nHeight > sUsable.bottom)
        nRows = (nY + nHeight - sUsable.bottom + nHeight - 1) / nHeight;
    if (nRows)
        (void)m_sEditor.Send(Scintilla::LINESCROLL, 0, nRows);
}
bool Backend_NVIM::HandleNotification(const Value &sNotification)
{
    if (sNotification.aItems.size() != 3 || sNotification.aItems[1].nType != 2 || sNotification.aItems[2].nType != 3)
        return false;
    const auto &aArgs = sNotification.aItems[2].aItems;
    if (sNotification.aItems[1].sString == "vimpad_yank")
    {
        if (!m_sYank.bEnabled || aArgs.size() != 10 || aArgs[6].nInteger != m_sYank.nViewEpoch ||
            aArgs[7].nInteger < -1 || aArgs[8].nInteger < -1 ||
            !std::all_of(
                aArgs.begin(), aArgs.end(), [](const Value &sArg) { return sArg.nType == 1; }) ||
            aArgs[0].nInteger != m_sSession.nPinnedBuffer || aArgs[1].nInteger < 0 || aArgs[2].nInteger < 1 ||
            aArgs[3].nInteger < aArgs[2].nInteger || aArgs[4].nInteger < 1 || aArgs[4].nInteger > 60000 ||
            aArgs[5].nInteger < 0 || aArgs[5].nInteger > UINT32_MAX || m_sJump.nToken || GetFocus() != m_hWindow)
            return true;
        ClearYank();
        m_sYank.nTick    = aArgs[1].nInteger;
        m_sYank.nFirst   = aArgs[2].nInteger;
        m_sYank.nLast    = aArgs[3].nInteger;
        m_sYank.nStart   = aArgs[7].nInteger;
        m_sYank.nEnd     = aArgs[8].nInteger;
        m_sYank.bBlock   = aArgs[9].nInteger != 0;
        m_sYank.nTimeout = aArgs[4].nInteger;
        m_sYank.nColor   = static_cast<DWORD>(aArgs[5].nInteger);
        if (!m_sSession.nStateId)
            m_sSession.bRefresh = true;
        return true;
    }
    if (sNotification.aItems[1].sString == "vimpad_jump_clear")
    {
        if (aArgs.size() == 1 && aArgs[0].nType == 1 && aArgs[0].nInteger == m_nNextToken)
        {
            ClearJump(false);
            // Neovim can answer a state request inside rpcrequest(), before
            // the mapping applies its destination. Sample again after Lua exits.
            m_sSession.bRefresh = true;
        }
        return true;
    }
    if (sNotification.aItems[1].sString == "vim_motions_changed" ||
        sNotification.aItems[1].sString == "vim_motions_save")
    {
        if (aArgs.empty() || aArgs[0].nType != 1 || aArgs[0].nInteger != m_sSession.nPinnedBuffer)
            return true;
        if (sNotification.aItems[1].sString == "vim_motions_changed")
        {
            ClearJump(true);
            ClearYank();
        }
        if (sNotification.aItems[1].sString == "vim_motions_save")
        {
            if (aArgs.size() != 2 || aArgs[1].nType != 1)
                return false;
            m_sSession.nSaveTick = aArgs[1].nInteger;
        }
        m_sSession.bRefresh = true;
        return true;
    }
    if (sNotification.aItems[1].sString != "redraw")
        return true;
    auto ChunksToText = [](const Value &sChunks)
    {
        std::string sText;
        if (sChunks.nType == 3)
            for (const Value &sChunk : sChunks.aItems)
                if (sChunk.nType == 3 && sChunk.aItems.size() >= 2 && sChunk.aItems[1].nType == 2)
                    sText += sChunk.aItems[1].sString;
        return sText;
    };
    for (const Value &sEvent : sNotification.aItems[2].aItems)
    {
        if (sEvent.nType != 3 || sEvent.aItems.empty() || sEvent.aItems[0].nType != 2)
            continue;
        const std::string &sName = sEvent.aItems[0].sString;
        for (size_t nIndex = 1; nIndex < sEvent.aItems.size(); ++nIndex)
        {
            const Value &sArgs = sEvent.aItems[nIndex];
            if (sArgs.nType != 3)
                continue;
            if (sName == "cmdline_show" && sArgs.aItems.size() >= 4 && sArgs.aItems[1].nType == 1 &&
                sArgs.aItems[2].nType == 2 && sArgs.aItems[3].nType == 2)
            {
                m_sCommandText     = ChunksToText(sArgs.aItems[0]);
                m_nCommandPosition = static_cast<size_t>(std::max<int64_t>(0, sArgs.aItems[1].nInteger));
                m_sCommandPrefix   = sArgs.aItems[2].sString + sArgs.aItems[3].sString;
                m_bCommandVisible  = true;
            }
            else if (sName == "cmdline_pos" && !sArgs.aItems.empty() && sArgs.aItems[0].nType == 1)
                m_nCommandPosition = static_cast<size_t>(std::max<int64_t>(0, sArgs.aItems[0].nInteger));
            else if (sName == "cmdline_hide")
                m_bCommandVisible = false;
            else if (sName == "msg_show" && sArgs.aItems.size() >= 2)
                m_sMessage = ChunksToText(sArgs.aItems[1]);
            else if (sName == "msg_clear")
                m_sMessage.clear();
            else if (sName == "flush")
                UpdateCommandBar();
        }
    }
    return true;
}
std::string Backend_NVIM::BuildStateArguments(bool bAcceptCurrent)
{
    std::string           sArgs;
    // Run the comparison and snapshot together, before serializing any document text.
    static constexpr char StateSnapshotLua[] = R"lua(
local function snapshot(nKnownBuffer, nKnownTick, nKnownEpoch, nKnownSequence, bAcceptCurrent)
  local nBuffer = vim.api.nvim_get_current_buf()
  if vim.g.vim_motions_buffer then assert(nBuffer == vim.g.vim_motions_buffer, 'Unexpected Neovim buffer') end
  local nTick = vim.api.nvim_buf_get_changedtick(nBuffer)
  local sStore = rawget(_G, '__vim_motions_sync')
  if not sStore then
    sStore = {nEpoch = 0}
    rawset(_G, '__vim_motions_sync', sStore)
  end
  local sJournal = sStore.sJournal
  -- A reset follows an authoritative host-to-Neovim text push. Reloads, detach,
  -- buffer switches and untracked tick changes also require a fresh baseline.
  if bAcceptCurrent or not sJournal or not sJournal.bValid or sJournal.nBuffer ~= nBuffer
      or sJournal.nObservedTick ~= nTick then
    if sJournal then
      sJournal.bValid = false
      sJournal.aChanges = {}
      sJournal.aCheckpoints = {}
    end
    sStore.nEpoch = sStore.nEpoch + 1
    sJournal = {nBuffer = nBuffer, nEpoch = sStore.nEpoch, nSequence = 0,
                nFirstSequence = 1, nBytes = 0, nObservedTick = nTick,
                aChanges = {}, aCheckpoints = {}, bValid = true}
    sStore.sJournal = sJournal
    local function notify()
      if vim.g.vim_motions_buffer and not sJournal.bNotified then
        sJournal.bNotified = true
        vim.rpcnotify(1, 'vim_motions_changed', nBuffer)
      end
    end
    local function record(nChangedTick, nFirst, nLast, aLines)
      if sStore.sJournal ~= sJournal or not sJournal.bValid then return true end
      notify()
      sJournal.nSequence = sJournal.nSequence + 1
      sJournal.nObservedTick = nChangedTick
      local nBytes = 64 + 16 * #aLines
      for _, sLine in ipairs(aLines) do nBytes = nBytes + #sLine + 1 end
      sJournal.aChanges[sJournal.nSequence] = {sJournal.nSequence, nFirst, nLast, aLines, nBytes}
      sJournal.nBytes = sJournal.nBytes + nBytes
      -- Bounded retention. An older client receives a full snapshot instead.
      while sJournal.nSequence - sJournal.nFirstSequence + 1 > 1024 or sJournal.nBytes > 4 * 1024 * 1024 do
        local sOld = sJournal.aChanges[sJournal.nFirstSequence]
        sJournal.nBytes = sJournal.nBytes - sOld[5]
        sJournal.aChanges[sJournal.nFirstSequence] = nil
        sJournal.nFirstSequence = sJournal.nFirstSequence + 1
      end
    end
    local function invalidate()
      if sStore.sJournal == sJournal then notify() end
      sJournal.bValid = false
      sJournal.aChanges = {}
      sJournal.aCheckpoints = {}
    end
    assert(vim.api.nvim_buf_attach(nBuffer, false, {
      on_lines = function(_, nBuf, nChangedTick, nFirst, nLast, nNewLast)
        if sStore.sJournal ~= sJournal or not sJournal.bValid then return true end
        local nBytes = vim.api.nvim_buf_get_offset(nBuf, nNewLast) - vim.api.nvim_buf_get_offset(nBuf, nFirst)
        if nBytes + 16 * (nNewLast - nFirst) > 4 * 1024 * 1024 then
          invalidate()
          return true
        end
        return record(nChangedTick, nFirst, nLast, vim.api.nvim_buf_get_lines(nBuf, nFirst, nNewLast, true))
      end,
      on_changedtick = function(_, _, nChangedTick)
        return record(nChangedTick, -1, -1, {})
      end,
      on_reload = invalidate,
      on_detach = invalidate,
    }))
  end
  sJournal.bNotified = false
  local bCanReplay = nKnownBuffer == nBuffer and nKnownEpoch == sJournal.nEpoch
      and nKnownSequence >= sJournal.nFirstSequence - 1 and nKnownSequence <= sJournal.nSequence
      and sJournal.aCheckpoints[nKnownSequence] == nKnownTick
  local nKind, aPayload, nBaseSequence = 0, vim.NIL, -1
  if bCanReplay then
    -- Only a later request acknowledging an issued checkpoint releases history.
    while sJournal.nFirstSequence <= nKnownSequence do
      local sOld = sJournal.aChanges[sJournal.nFirstSequence]
      sJournal.nBytes = sJournal.nBytes - sOld[5]
      sJournal.aChanges[sJournal.nFirstSequence] = nil
      sJournal.nFirstSequence = sJournal.nFirstSequence + 1
    end
    nBaseSequence = nKnownSequence
    if nKnownSequence < sJournal.nSequence then
      nKind, aPayload = 2, {}
      for nSequence = nKnownSequence + 1, sJournal.nSequence do
        local sChange = sJournal.aChanges[nSequence]
        aPayload[#aPayload + 1] = {sChange[1], sChange[2], sChange[3], sChange[4]}
      end
    end
  elseif not bAcceptCurrent then
    local nLines = vim.api.nvim_buf_line_count(nBuffer)
    if nLines > 32768 or vim.api.nvim_buf_get_offset(nBuffer, nLines) > 1024 * 1024 then
      nKind, aPayload = 3, {nLines}
    else
      nKind = 1
      aPayload = vim.api.nvim_buf_get_lines(nBuffer, 0, -1, true)
    end
  end
  for nSequence in pairs(sJournal.aCheckpoints) do
    if nSequence < sJournal.nFirstSequence - 1 then sJournal.aCheckpoints[nSequence] = nil end
  end
  sJournal.aCheckpoints[sJournal.nSequence] = nTick
  return {nBuffer, nTick, sJournal.nEpoch, nBaseSequence, sJournal.nSequence, nKind, aPayload,
          vim.api.nvim_win_get_cursor(0), {vim.fn.mode(1), vim.fn.getpos('v'), vim.o.selection}}
end
_G.__vim_motions_state = snapshot
return snapshot(...)
)lua";
    static constexpr char StateRequestLua[]  = "return _G.__vim_motions_state(...)";
    AppendMsgPackArrayHeader(sArgs, 2);
    // Install the collector once during host synchronization. Per-key RPCs stay small.
    AppendMsgPackString(sArgs, bAcceptCurrent ? StateSnapshotLua : StateRequestLua);
    AppendMsgPackArrayHeader(sArgs, 5);
    AppendMsgPackInteger(sArgs, m_sSession.nSyncedBuffer);
    AppendMsgPackInteger(sArgs, m_sSession.nSyncedChangedTick);
    AppendMsgPackInteger(sArgs, m_sSession.nSyncedEpoch);
    AppendMsgPackInteger(sArgs, m_sSession.nSyncedSequence);
    AppendMsgPackBoolean(sArgs, bAcceptCurrent);
    return sArgs;
}
bool Backend_NVIM::RequestNeovimState()
{
    if (m_sSession.nStateId || m_sSession.nCaretId || m_bMouseSelecting)
        return true;
    m_sSession.bRefresh       = false;
    m_sSession.nStateRevision = m_sSession.nRevision;
    if (!SendRpc("nvim_exec_lua", BuildStateArguments(), m_sSession.nStateId))
        return false;
    return true;
}
bool Backend_NVIM::SendKey(const std::string &sKey)
{
    std::string sArgs;
    AppendMsgPackArrayHeader(sArgs, 1);
    AppendMsgPackString(sArgs, sKey);
    unsigned nUnused = 0;
    return SendRpc("nvim_input", sArgs, nUnused, true);
}
bool Backend_NVIM::RequestCaretSync()
{
    if (m_bSyncSelection)
    {
        // Scintilla uses a half-open byte range. Supply both the upper boundary
        // and the previous character so Lua can honor Neovim's selection option.
        const LRESULT         nCaret             = m_sSession.nKnownCaret;
        const LRESULT         nUpper             = std::max(nCaret, m_nSelectionAnchor);
        const LRESULT         nPrevious          = m_sEditor.Send(Scintilla::POSITIONBEFORE, nUpper);
        static constexpr char SelectionSyncLua[] = R"lua(
local nAnchorLine, nAnchorColumn, nCaretLine, nCaretColumn, nPreviousLine, nPreviousColumn = ...
local bEmpty = nAnchorLine == nCaretLine and nAnchorColumn == nCaretColumn
local sMode = vim.fn.mode(1):sub(1, 1)
if not bEmpty or sMode == 'n' or sMode == 'v' or sMode == 'V' or sMode == '\22' then
  vim.api.nvim_feedkeys(vim.api.nvim_replace_termcodes('<C-\\><C-n>', true, false, true), 'nx', false)
end
if nAnchorLine == nCaretLine and nAnchorColumn == nCaretColumn then
  vim.api.nvim_win_set_cursor(0, {nCaretLine, nCaretColumn})
  return
end
if vim.o.selection ~= 'exclusive' then
  if nAnchorLine < nCaretLine or (nAnchorLine == nCaretLine and nAnchorColumn < nCaretColumn) then
    nCaretLine, nCaretColumn = nPreviousLine, nPreviousColumn
  else
    nAnchorLine, nAnchorColumn = nPreviousLine, nPreviousColumn
  end
end
vim.cmd('normal! v')
vim.api.nvim_win_set_cursor(0, {nAnchorLine, nAnchorColumn})
vim.cmd('normal! o')
vim.api.nvim_win_set_cursor(0, {nCaretLine, nCaretColumn})
)lua";
        std::string           sArgs;
        AppendMsgPackArrayHeader(sArgs, 2);
        AppendMsgPackString(sArgs, SelectionSyncLua);
        AppendMsgPackArrayHeader(sArgs, 6);
        for (const LRESULT nPosition : {m_nSelectionAnchor, nCaret, nPrevious})
        {
            AppendMsgPackInteger(sArgs, m_sEditor.Send(Scintilla::LINEFROMPOSITION, nPosition) + 1);
            AppendMsgPackInteger(sArgs, nPosition - m_sEditor.LineStart(nPosition));
        }
        m_nSelectionRevision       = m_sSession.nRevision;
        m_sSession.nRequestedCaret = nCaret;
        return SendRpc("nvim_exec_lua", sArgs, m_sSession.nCaretId);
    }
    const LRESULT nPosition = m_sSession.nKnownCaret;
    const LRESULT nLine     = m_sEditor.Send(Scintilla::LINEFROMPOSITION, nPosition);
    const LRESULT nColumn   = nPosition - m_sEditor.LineStart(nPosition);
    std::string   sArgs;
    AppendMsgPackArrayHeader(sArgs, 2);
    AppendMsgPackInteger(sArgs, 0);
    AppendMsgPackArrayHeader(sArgs, 2);
    AppendMsgPackInteger(sArgs, nLine + 1);
    AppendMsgPackInteger(sArgs, nColumn);
    m_sSession.nRequestedCaret = nPosition;
    return SendRpc("nvim_win_set_cursor", sArgs, m_sSession.nCaretId);
}
void Backend_NVIM::OnCaretMoved(LRESULT nPosition)
{
    if (m_bMouseSelecting || m_bSyncSelection || m_sSession.bFailed || m_sSession.bApplyingState ||
        nPosition == m_sSession.nKnownCaret || m_sEditor.Send(Scintilla::GETDOCPOINTER) != m_sSession.nDocument ||
        HostChanged())
        return;
    m_sSession.nKnownCaret = nPosition;
    m_nViewAnchor          = m_sEditor.Send(Scintilla::GETANCHOR);
    ++m_sSession.nRevision;
    const Mode eMode = m_sSession.eMode;
    if ((eMode == Mode::Normal || eMode == Mode::VisualCharacter || eMode == Mode::VisualLine ||
         eMode == Mode::VisualBlock) &&
        !SendKey("<Esc>"))
    {
        StopAndReportError(L"Could not cancel the pending Neovim command.");
        return;
    }
    if (!m_sSession.nCaretId && !RequestCaretSync())
    {
        StopAndReportError(L"Could not synchronize the caret with Neovim.");
        return;
    }
    if (!m_sSession.nTimer && SetTimer(m_hWindow, NeovimResponseTimerId, 10, nullptr))
        m_sSession.nTimer = NeovimResponseTimerId;
    if (!m_sSession.nTimer)
        StopAndReportError(L"Could not start the Neovim response timer.");
}
void Backend_NVIM::FinishMouseSelection()
{
    m_bMouseSelecting = false;
    m_bMouseFinishing = false;
    if (m_sSession.bFailed || m_sEditor.Send(Scintilla::GETDOCPOINTER) != m_sSession.nDocument || HostChanged())
        return;
    // Rectangular and multiple selections are not representable by this path.
    if (m_sEditor.Send(Scintilla::GETSELECTIONMODE) != 0 || m_sEditor.Send(Scintilla::GETSELECTIONS) != 1)
        return;
    m_nSelectionAnchor     = m_sEditor.Send(Scintilla::GETANCHOR);
    m_sSession.nKnownCaret = m_sEditor.Caret();
    m_bSyncSelection       = true;
    ++m_sSession.nRevision;
    if (!m_sSession.nCaretId && !RequestCaretSync())
        StopAndReportError(L"Could not synchronize the mouse selection with Neovim.");
}
bool Backend_NVIM::SyncNeovim(const std::string &sText, LRESULT nLine, LRESULT nColumn)
{
    InvalidateSyncedRevision();
    // Stage raw blocks outside the live buffer. Only the final atomic request
    // publishes them, so an interrupted upload cannot expose half a document.
    static constexpr char StageLua[]  = R"lua(
local sPage, bFirst = ...
if bFirst then _G.__vimpad_pages = {} end
table.insert(_G.__vimpad_pages, sPage)
)lua";
    static constexpr char CommitLua[] = R"lua(
local nExpected, sLast, bModified = ...
local nBuffer = vim.api.nvim_get_current_buf()
if nExpected == -1 then
  -- Existing installations preserve the old bootstrap and its filename-based
  -- BufWriteCmd. Replace only the handler for our temporary acwrite buffer.
  local sName = vim.fn.fnamemodify(vim.api.nvim_buf_get_name(nBuffer), ':t')
  assert(vim.bo.buftype == 'acwrite' and sName:match('%-vim%-motions%-buffer$'))
  if not vim.g.vim_motions_buffer then
    vim.api.nvim_clear_autocmds({event = 'BufWriteCmd', pattern = sName})
    vim.g.vim_motions_buffer = nBuffer
  end
  assert(nBuffer == vim.g.vim_motions_buffer)
  vim.api.nvim_create_autocmd('BufWriteCmd', {
    buffer = nBuffer,
    callback = function()
      vim.rpcnotify(1, 'vim_motions_save', nBuffer, vim.api.nvim_buf_get_changedtick(nBuffer))
    end,
  })
end
assert(nBuffer == vim.g.vim_motions_buffer and (nExpected == -1 or nExpected == nBuffer))
local aPages = _G.__vimpad_pages or {}
_G.__vimpad_pages = nil
table.insert(aPages, sLast)
local function applyPages()
  local aParts, bFirst = {}, true
  if _G.__vim_motions_sync then _G.__vim_motions_sync.sJournal.bValid = false end
  for i, sPage in ipairs(aPages) do
    local aLines = {}
    local nStart = 1
    while true do
      local nEnd = sPage:find('\n', nStart, true)
      if not nEnd then break end
      local sLine = sPage:sub(nStart, nEnd - 1)
      if #aParts > 0 then
        table.insert(aParts, sLine)
        sLine, aParts = table.concat(aParts), {}
      end
      table.insert(aLines, sLine)
      nStart = nEnd + 1
    end
    if nStart <= #sPage then table.insert(aParts, sPage:sub(nStart)) end
    if i == #aPages then table.insert(aLines, table.concat(aParts)) end
    if #aLines > 0 then
      if not bFirst and vim.o.undolevels ~= -1 then vim.cmd('undojoin') end
      vim.api.nvim_buf_set_lines(nBuffer, bFirst and 0 or -1, -1, true, aLines)
      bFirst = false
    end
  end
end
if nExpected == -1 then
  -- The initial host text is the undo baseline. Preserve the local option
  -- exactly, including inheritance from the global undolevels setting.
  local tOptions = vim.bo[nBuffer]
  local nUndoLevels = tOptions.undolevels
  tOptions.undolevels = -1
  local bOk, sError = pcall(applyPages)
  tOptions.undolevels = nUndoLevels
  if not bOk then error(sError) end
  tOptions.modified = bModified
else
  applyPages()
end
)lua";
    const auto            nRevision   = m_sSession.nHostRevision;
    std::string           sPage;
    constexpr size_t      PageSize = 1024 * 1024;
    sPage.reserve(PageSize);
    size_t nLines = 0;
    bool   bFirst = true;
    for (size_t i = 0; i < sText.size(); ++i)
    {
        char ch = sText[i];
        if (ch == '\r')
        {
            if (i + 1 < sText.size() && sText[i + 1] == '\n')
                ++i;
            ch = '\n';
        }
        sPage += ch;
        if (ch == '\n')
            ++nLines;
        if (sPage.size() == PageSize || nLines == 32768)
        {
            std::string sStage;
            AppendMsgPackArrayHeader(sStage, 2);
            AppendMsgPackString(sStage, StageLua);
            AppendMsgPackArrayHeader(sStage, 2);
            AppendMsgPackString(sStage, sPage);
            AppendMsgPackBoolean(sStage, bFirst);
            Value sReply;
            if (!CallRpcAndWait("nvim_exec_lua", sStage, sReply))
                return false;
            bFirst = false;
            sPage.clear();
            nLines = 0;
        }
    }
    if (nRevision != m_sSession.nHostRevision || m_sEditor.Send(Scintilla::GETDOCPOINTER) != m_sSession.nDocument)
        return false;
    std::string sArgs;
    AppendMsgPackArrayHeader(sArgs, 1);
    AppendMsgPackArrayHeader(sArgs, 3);
    AppendMsgPackArrayHeader(sArgs, 2);
    AppendMsgPackString(sArgs, "nvim_exec_lua");
    AppendMsgPackArrayHeader(sArgs, 2);
    AppendMsgPackString(sArgs, CommitLua);
    AppendMsgPackArrayHeader(sArgs, 3);
    AppendMsgPackInteger(sArgs, m_sSession.nPinnedBuffer);
    AppendMsgPackString(sArgs, sPage);
    AppendMsgPackBoolean(sArgs, m_sEditor.Send(Scintilla::GETMODIFY) != 0);
    AppendMsgPackArrayHeader(sArgs, 2);
    AppendMsgPackString(sArgs, "nvim_win_set_cursor");
    AppendMsgPackArrayHeader(sArgs, 2);
    AppendMsgPackInteger(sArgs, 0);
    AppendMsgPackArrayHeader(sArgs, 2);
    AppendMsgPackInteger(sArgs, nLine + 1);
    AppendMsgPackInteger(sArgs, nColumn);
    AppendMsgPackArrayHeader(sArgs, 2);
    AppendMsgPackString(sArgs, "nvim_exec_lua");
    sArgs += BuildStateArguments(true);
    Value sResult;
    if (!CallRpcAndWait("nvim_call_atomic", sArgs, sResult) || sResult.nType != 3 || sResult.aItems.size() != 2 ||
        sResult.aItems[1].nType != 0 || sResult.aItems[0].nType != 3 || sResult.aItems[0].aItems.size() != 3)
        return false;
    const Value &sRevision = sResult.aItems[0].aItems[2];
    if (sRevision.nType != 3 || sRevision.aItems.size() != 9 || sRevision.aItems[0].nType != 1 ||
        sRevision.aItems[0].nInteger <= 0 || sRevision.aItems[1].nType != 1 || sRevision.aItems[1].nInteger < 0 ||
        sRevision.aItems[2].nType != 1 || sRevision.aItems[2].nInteger <= 0 || sRevision.aItems[4].nType != 1 ||
        sRevision.aItems[4].nInteger < 0 || sRevision.aItems[5].nType != 1 || sRevision.aItems[5].nInteger != 0)
        return false;
    if (m_sSession.nPinnedBuffer != -1 && m_sSession.nPinnedBuffer != sRevision.aItems[0].nInteger)
        return false;
    m_sSession.nPinnedBuffer    = sRevision.aItems[0].nInteger;
    m_sSession.nAppliedRevision = nRevision;
    m_sSession.bVerifyText      = false;
    const auto nBreak           = sText.find_first_of("\r\n");
    const auto nEol             = m_sEditor.Send(Scintilla::GETEOLMODE);
    m_sSession.sEol = nBreak == std::string::npos ? (nEol == Scintilla::EOL_CRLF ? "\r\n"
                                                     : nEol == Scintilla::EOL_CR ? "\r"
                                                                                 : "\n")
                                                  : sText.substr(nBreak, sText.compare(nBreak, 2, "\r\n") == 0 ? 2 : 1);
    m_sSession.aBlocks.clear();
    m_sSession.nLength = 0;
    ReplaceMirror(0, 0, sText, 0, sText.size());
    m_sSession.nSyncedBuffer      = sRevision.aItems[0].nInteger;
    m_sSession.nSyncedChangedTick = sRevision.aItems[1].nInteger;
    m_sSession.nSyncedEpoch       = sRevision.aItems[2].nInteger;
    m_sSession.nSyncedSequence    = sRevision.aItems[4].nInteger;
    return true;
}
std::string Backend_NVIM::GetEditorText()
{
    size_t      nLength = static_cast<size_t>(m_sEditor.DocumentLength());
    std::string sText(nLength + 1, '\0');
    (void)m_sEditor.Send(Scintilla::GETTEXT, nLength + 1, reinterpret_cast<LPARAM>(sText.data()));
    sText.resize(nLength);
    return sText;
}
bool Backend_NVIM::ContainsNoNulBytes(const std::string &sText)
{
    for (unsigned char nChar : sText)
        if (nChar == 0)
            return false;
    return true;
}
void Backend_NVIM::OnModified()
{
    if (!m_sSession.bApplyingState)
    {
        ClearYank();
        ++m_sSession.nHostRevision;
    }
}

bool Backend_NVIM::HostChanged()
{
    if (m_sEditor.Send(Scintilla::GETDOCPOINTER) != m_sSession.nDocument ||
        static_cast<size_t>(m_sEditor.DocumentLength()) != m_sSession.nLength)
        return true;
    // The standalone DLL has no Notepad++ notification source. Recheck after
    // view transitions and whenever insert/delete notifications may be masked.
    const bool bTracking = m_pSaveHandler && (m_sEditor.Send(Scintilla::GETMODEVENTMASK) & 3) == 3;
    if (bTracking && !m_sSession.bVerifyText && m_sSession.nHostRevision == m_sSession.nAppliedRevision)
        return false;
    size_t nOffset = 0;
    for (const auto &sBlock : m_sSession.aBlocks)
    {
        const auto *pData =
            reinterpret_cast<const char *>(m_sEditor.Send(Scintilla::GETRANGEPOINTER, nOffset, sBlock.size()));
        if (!pData || std::memcmp(pData, sBlock.data(), sBlock.size()))
            return true;
        nOffset += sBlock.size();
    }
    m_sSession.bVerifyText      = !bTracking;
    m_sSession.nAppliedRevision = m_sSession.nHostRevision;
    return false;
}

// Rebuild just the boundary blocks and the inserted range. Moving later
// string descriptors avoids shifting the entire tail on each inserted byte.
void Backend_NVIM::ReplaceMirror(size_t nStart, size_t nEnd, const std::string &sText, size_t nOffset, size_t nLength)
{
    auto  &aBlocks = m_sSession.aBlocks;
    size_t nFirst = 0, nBase = 0;
    while (nFirst < aBlocks.size() && nBase + aBlocks[nFirst].size() < nStart)
        nBase += aBlocks[nFirst++].size();
    size_t nLast = nFirst, nLimit = nBase;
    while (nLast < aBlocks.size() && nLimit <= nEnd)
        nLimit += aBlocks[nLast++].size();
    constexpr size_t         BlockSize = 65536;
    std::vector<std::string> aNew;
    auto                     append = [&](const char *pData, size_t nBytes)
    {
        while (nBytes)
        {
            if (aNew.empty() || aNew.back().size() == BlockSize)
                aNew.emplace_back();
            const auto nTake = std::min(nBytes, BlockSize - aNew.back().size());
            aNew.back().append(pData, nTake);
            pData += nTake;
            nBytes -= nTake;
        }
    };
    if (nStart > nBase)
        append(aBlocks[nFirst].data(), nStart - nBase);
    append(sText.data() + nOffset, nLength);
    if (nLimit > nEnd)
        append(aBlocks[nLast - 1].data() + aBlocks[nLast - 1].size() - (nLimit - nEnd), nLimit - nEnd);
    auto it = aBlocks.erase(aBlocks.begin() + nFirst, aBlocks.begin() + nLast);
    aBlocks.insert(it, std::make_move_iterator(aNew.begin()), std::make_move_iterator(aNew.end()));
    m_sSession.nLength = m_sSession.nLength - (nEnd - nStart) + nLength;
}

std::string Backend_NVIM::DocumentLineEnding() { return m_sSession.sEol; }
std::string Backend_NVIM::RestoreDocumentLineEndings(const std::string &sText)
{
    const std::string sEol = DocumentLineEnding();
    if (sEol == "\n")
        return sText;
    std::string sResult;
    for (char nChar : sText)
        if (nChar == '\n')
            sResult += sEol;
        else
            sResult += nChar;
    return sResult;
}
void Backend_NVIM::InvalidateSyncedRevision()
{
    m_sSession.nSyncedBuffer      = -1;
    m_sSession.nSyncedChangedTick = -1;
    m_sSession.nSyncedEpoch       = -1;
    m_sSession.nSyncedSequence    = -1;
}
bool Backend_NVIM::ApplyTextReplacement(size_t nStart, size_t nEnd, const std::string &sText)
{
    if (nStart > nEnd || nEnd > m_sSession.nLength)
        return false;
    // Limit the comparison to the supplied replacement range, including on the
    // full-snapshot recovery path. Small line updates never scan the whole file.
    const auto *pRange =
        reinterpret_cast<const char *>(m_sEditor.Send(Scintilla::GETRANGEPOINTER, nStart, nEnd - nStart));
    if (nEnd != nStart && !pRange)
        return false;
    const size_t nBase   = nStart;
    size_t       nPrefix = 0;
    while (nStart < nEnd && nPrefix < sText.size() && pRange[nStart - nBase] == sText[nPrefix])
    {
        ++nStart;
        ++nPrefix;
    }
    size_t nNewEnd = sText.size();
    while (nEnd > nStart && nNewEnd > nPrefix && pRange[nEnd - nBase - 1] == sText[nNewEnd - 1])
    {
        --nEnd;
        --nNewEnd;
    }
    if (nStart == nEnd && nPrefix == nNewEnd)
        return true;
    (void)m_sEditor.Send(Scintilla::SETTARGETSTART, nStart);
    (void)m_sEditor.Send(Scintilla::SETTARGETEND, nEnd);
    const size_t  nNewLength = nNewEnd - nPrefix;
    const LRESULT nReplaced =
        m_sEditor.Send(Scintilla::REPLACETARGET, nNewLength, reinterpret_cast<LPARAM>(sText.data() + nPrefix));
    if (nReplaced != static_cast<LRESULT>(nNewLength))
        return false;
    ReplaceMirror(nStart, nEnd, sText, nPrefix, nNewLength);
    return true;
}
bool Backend_NVIM::StartNeovimProcess()
{
    HMODULE hModule = nullptr;
    if (!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&ModuleAnchor), &hModule))
        return false;
    wchar_t aPath[32768];
    DWORD   nLength = GetModuleFileNameW(hModule, aPath, 32768);
    if (!nLength || nLength == 32768)
        return false;
    std::wstring sPath(aPath, nLength);
    size_t       nSlash = sPath.find_last_of(L"\\/");
    if (nSlash == std::wstring::npos)
        return false;
    std::wstring sConfigPath  = sPath.substr(0, nSlash) + L"\\config\\vimpad.lua";
    int          nConfigBytes = WideCharToMultiByte(
        CP_UTF8, 0, sConfigPath.data(), static_cast<int>(sConfigPath.size()), nullptr, 0, nullptr, nullptr);
    if (nConfigBytes <= 0)
        return false;
    m_sPluginConfigPath.resize(nConfigBytes);
    WideCharToMultiByte(
        CP_UTF8, 0, sConfigPath.data(), static_cast<int>(sConfigPath.size()), m_sPluginConfigPath.data(), nConfigBytes,
        nullptr, nullptr);
    std::wstring sNeovimDir = sPath.substr(0, nSlash) + L"\\neovim";
    sPath                   = sNeovimDir + L"\\bin\\nvim.exe";
    SECURITY_ATTRIBUTES sSecurity{sizeof(sSecurity), nullptr, TRUE};
    HANDLE              hChildInput = nullptr, hChildOutput = nullptr;
    if (!RpcPipe::CreateInput(m_sSession.hInput, hChildInput) ||
        !CreatePipe(&m_sSession.hOutput, &hChildOutput, &sSecurity, 0))
    {
        CloseHandleAndReset(hChildInput);
        CloseHandleAndReset(hChildOutput);
        return false;
    }
    SetHandleInformation(m_sSession.hInput, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(m_sSession.hOutput, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW sStartup{};
    sStartup.cb         = sizeof(sStartup);
    sStartup.dwFlags    = STARTF_USESTDHANDLES;
    sStartup.hStdInput  = hChildInput;
    sStartup.hStdOutput = hChildOutput;
    sStartup.hStdError  = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION sProcess{};
    std::wstring        sCommand =
        L"\"" + sPath +
        L"\" --embed --cmd \"lua vim.opt.runtimepath:prepend(vim.fn.fnamemodify(vim.v.progpath, ':h:h'))\" -u \"" +
        sNeovimDir + L"\\vim-motions-init.lua\" -i NONE -n";

    BOOL bStarted = CreateProcessW(
        sPath.c_str(), sCommand.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &sStartup,
        &sProcess);
    CloseHandleAndReset(hChildInput);
    CloseHandleAndReset(hChildOutput);
    if (!bStarted)
        return false;
    CloseHandle(sProcess.hThread);
    m_sSession.hProcess = sProcess.hProcess;
    return true;
}
void Backend_NVIM::StopAndReportError(const wchar_t *pMessage)
{
    if (m_sSession.bFailed)
        return;
    m_sSession.bFailed = true;
    if (m_pFailureHandler)
        m_pFailureHandler(m_pFailureContext);
    StopNeovimProcess();
    MessageBoxW(m_hWindow, pMessage, L"Neovim prototype", MB_OK | MB_ICONERROR);
}
Backend_NVIM::SyncResult Backend_NVIM::ReadSnapshot(int64_t nTick, int64_t nLines, std::string &sText)
{
    static constexpr char PageLua[] = R"lua(
local nBuffer, nTick, nLines, nRow, nColumn = ...
local api = vim.api
if api.nvim_get_current_buf() ~= nBuffer or api.nvim_buf_get_changedtick(nBuffer) ~= nTick then return false end
local nStart = api.nvim_buf_get_offset(nBuffer, nRow)
local nLimit = 1024 * 1024
local nLow, nHigh = nRow, math.min(nRow + 32768, nLines)
while nLow < nHigh do
  local nMid = math.ceil((nLow + nHigh) / 2)
  if api.nvim_buf_get_offset(nBuffer, nMid) - nStart <= nLimit then nLow = nMid
  else nHigh = nMid - 1 end
end
if nLow == nRow then
  local nEnd = nColumn + nLimit
  local bLast = api.nvim_buf_get_offset(nBuffer, nRow + 1) - nStart <= nEnd + 1
  local sPart = api.nvim_buf_get_text(nBuffer, nRow, nColumn, nRow, bLast and -1 or nEnd, {})[1]
  return {bLast and nRow+1 or nRow, bLast and 0 or nEnd, sPart}
end
return {nLow, 0, table.concat(api.nvim_buf_get_lines(nBuffer, nRow, nLow, true), '\n')}
)lua";
    int64_t               nRow = 0, nColumn = 0;
    while (nRow < nLines)
    {
        std::string sArgs;
        AppendMsgPackArrayHeader(sArgs, 2);
        AppendMsgPackString(sArgs, PageLua);
        AppendMsgPackArrayHeader(sArgs, 5);
        for (auto nValue : {m_sSession.nPinnedBuffer, nTick, nLines, nRow, nColumn})
            AppendMsgPackInteger(sArgs, nValue);
        Value sPage;
        if (!CallRpcAndWait("nvim_exec_lua", sArgs, sPage))
            return SyncResult::FAILED;
        if (sPage.nType == 4)
            return SyncResult::RESYNC;
        const auto &a = sPage.aItems;
        if (sPage.nType != 3 || a.size() != 3 || a[0].nType != 1 || a[1].nType != 1 || a[2].nType != 2)
            return SyncResult::FAILED;
        const auto nNext = a[0].nInteger, nOffset = a[1].nInteger;
        if (nNext < nRow || nNext > nLines || (nNext == nRow ? nOffset <= nColumn : nOffset != 0))
            return SyncResult::FAILED;
        sText += RestoreDocumentLineEndings(a[2].sString);
        if (nNext > nRow && nNext < nLines)
            sText += m_sSession.sEol;
        nRow    = nNext;
        nColumn = nOffset;
    }
    return SyncResult::APPLIED;
}

Backend_NVIM::SyncResult Backend_NVIM::SyncDocument(const Value &sResult)
{
    // ScopedTimer sTimer("Apply state to Scintilla");
    if (sResult.nType != 3 || sResult.aItems.size() != 9)
        return SyncResult::FAILED;
    for (size_t nIndex = 0; nIndex < 6; ++nIndex)
        if (sResult.aItems[nIndex].nType != 1)
            return SyncResult::FAILED;
    const int64_t nBuffer       = sResult.aItems[0].nInteger;
    const int64_t nChangedTick  = sResult.aItems[1].nInteger;
    const int64_t nEpoch        = sResult.aItems[2].nInteger;
    const int64_t nBaseSequence = sResult.aItems[3].nInteger;
    const int64_t nSequence     = sResult.aItems[4].nInteger;
    const int64_t nKind         = sResult.aItems[5].nInteger;
    const Value  &sPayload      = sResult.aItems[6];
    const Value  &sCursor       = sResult.aItems[7];
    const Value  &sModeState    = sResult.aItems[8];
    if (nBuffer != m_sSession.nPinnedBuffer || nBuffer <= 0 || nChangedTick < 0 || nEpoch <= 0 || nSequence < 0 ||
        nKind < 0 || nKind > 3 || (nKind == 0 ? sPayload.nType != 0 : sPayload.nType != 3) || sCursor.nType != 3 ||
        sCursor.aItems.size() != 2 || sCursor.aItems[0].nType != 1 || sCursor.aItems[0].nInteger < 1 ||
        sCursor.aItems[1].nType != 1 || sCursor.aItems[1].nInteger < 0 || sModeState.nType != 3 ||
        sModeState.aItems.size() != 3 || sModeState.aItems[0].nType != 2 || sModeState.aItems[0].sString.empty() ||
        sModeState.aItems[1].nType != 3 || sModeState.aItems[1].aItems.size() != 4 ||
        sModeState.aItems[1].aItems[1].nType != 1 || sModeState.aItems[1].aItems[2].nType != 1 ||
        sModeState.aItems[2].nType != 2)
        return SyncResult::FAILED;
    if (nKind != 1 && nKind != 3 &&
        (nBuffer != m_sSession.nSyncedBuffer || nEpoch != m_sSession.nSyncedEpoch ||
         nBaseSequence != m_sSession.nSyncedSequence || nSequence < nBaseSequence ||
         (nKind == 0 && (nSequence != nBaseSequence || nChangedTick != m_sSession.nSyncedChangedTick))))
        return SyncResult::RESYNC;
    const bool bDocumentChanged = m_sEditor.Send(Scintilla::GETDOCPOINTER) != m_sSession.nDocument || HostChanged();
    if (bDocumentChanged)
        return SyncResult::SKIPPED;
    std::vector<NeovimLineUpdate> aUpdates;
    if (nKind == 2)
    {
        int64_t nExpectedSequence = nBaseSequence;
        int64_t nLineCount        = m_sEditor.Send(Scintilla::GETLINECOUNT);
        for (const Value &sUpdate : sPayload.aItems)
        {
            if (sUpdate.nType != 3 || sUpdate.aItems.size() != 4 || sUpdate.aItems[0].nType != 1 ||
                sUpdate.aItems[1].nType != 1 || sUpdate.aItems[2].nType != 1 || sUpdate.aItems[3].nType != 3)
                return SyncResult::FAILED;
            if (nExpectedSequence == INT64_MAX || sUpdate.aItems[0].nInteger != ++nExpectedSequence)
                return SyncResult::RESYNC;
            const int64_t nFirst = sUpdate.aItems[1].nInteger;
            const int64_t nLast  = sUpdate.aItems[2].nInteger;
            const auto   &aLines = sUpdate.aItems[3].aItems;
            if (nFirst == -1 && nLast == -1 && aLines.empty())
                continue; // changedtick advanced without changing text.
            if (nFirst < 0 || nLast < nFirst || nLast > nLineCount)
                return SyncResult::RESYNC;
            NeovimLineUpdate sLineUpdate{static_cast<size_t>(nFirst), static_cast<size_t>(nLast), {}};
            for (const Value &sLine : aLines)
            {
                if (sLine.nType != 2 || sLine.sString.find('\n') != std::string::npos ||
                    !ContainsNoNulBytes(sLine.sString))
                    return SyncResult::FAILED;
                sLineUpdate.aLines.push_back(sLine.sString);
            }
            // Neovim reports deleting every line as an empty replacement; both
            // editors retain one implicit empty logical line afterward.
            nLineCount = std::max<int64_t>(1, nLineCount + static_cast<int64_t>(aLines.size()) - (nLast - nFirst));
            aUpdates.push_back(std::move(sLineUpdate));
        }
        if (nExpectedSequence != nSequence)
            return SyncResult::RESYNC;
    }
    struct StateUpdateGuard
    {
        bool &bApplying;
        explicit StateUpdateGuard(bool &bFlag) : bApplying(bFlag) { bApplying = true; }
        ~StateUpdateGuard() { bApplying = false; }
    } sGuard(m_sSession.bApplyingState);
    if (nKind == 3)
    {
        if (sPayload.aItems.size() != 1 || sPayload.aItems[0].nType != 1 || sPayload.aItems[0].nInteger < 1)
            return SyncResult::FAILED;
        std::string sText;
        const auto  eResult = ReadSnapshot(nChangedTick, sPayload.aItems[0].nInteger, sText);
        if (eResult != SyncResult::APPLIED)
            return eResult;
        if (HostChanged())
            return SyncResult::SKIPPED;
        if (!ApplyTextReplacement(0, m_sSession.nLength, sText))
            return SyncResult::FAILED;
    }
    else if (nKind == 1)
    {
        std::string sText;
        for (size_t nIndex = 0; nIndex < sPayload.aItems.size(); ++nIndex)
        {
            if (sPayload.aItems[nIndex].nType != 2)
                return SyncResult::FAILED;
            if (nIndex)
                sText += '\n';
            sText += sPayload.aItems[nIndex].sString;
        }
        const std::string sNewText = RestoreDocumentLineEndings(sText);
        if (sPayload.aItems.empty() || !ApplyTextReplacement(0, m_sSession.nLength, sNewText))
            return SyncResult::FAILED;
    }
    else if (nKind == 2)
    {
        const std::string sEol = DocumentLineEnding();
        for (const auto &sUpdate : aUpdates)
        {
            const size_t nLineCount = static_cast<size_t>(m_sEditor.Send(Scintilla::GETLINECOUNT));
            const size_t nLength    = m_sSession.nLength;
            const size_t nStart =
                sUpdate.nFirstLine == nLineCount
                    ? nLength
                    : static_cast<size_t>(m_sEditor.Send(Scintilla::POSITIONFROMLINE, sUpdate.nFirstLine));
            const size_t nEnd =
                sUpdate.nLastLine == nLineCount
                    ? nLength
                    : static_cast<size_t>(m_sEditor.Send(Scintilla::POSITIONFROMLINE, sUpdate.nLastLine));
            const size_t nPreviousEnd =
                sUpdate.nFirstLine
                    ? static_cast<size_t>(m_sEditor.Send(Scintilla::GETLINEENDPOSITION, sUpdate.nFirstLine - 1))
                    : 0;
            const auto sReplacement = BuildLineReplacement(sUpdate, nLineCount, nStart, nEnd, nPreviousEnd, sEol);
            if (!ApplyTextReplacement(sReplacement.nStart, sReplacement.nEnd, sReplacement.sText))
                return SyncResult::FAILED;
        }
    }
    const Mode eMode = static_cast<Mode>(sModeState.aItems[0].sString[0]);
    if (eMode != m_sSession.eMode)
    {
        const bool bInsert = eMode == Mode::Insert || eMode == Mode::Replace;
        (void)m_sEditor.Send(
            Scintilla::SETCARETSTYLE, bInsert ? Scintilla::CARETSTYLE_LINE : Scintilla::CARETSTYLE_BLOCK);
        (void)m_sEditor.Send(Scintilla::SETCARETPERIOD, bInsert ? m_nOriginalCaretPeriod : 0);
        m_sSession.eMode = eMode;
    }
    const LRESULT nLine   = static_cast<LRESULT>(sCursor.aItems[0].nInteger - 1);
    const LRESULT nStart  = m_sEditor.Send(Scintilla::POSITIONFROMLINE, nLine);
    const LRESULT nCaret  = nStart + static_cast<LRESULT>(sCursor.aItems[1].nInteger);
    const bool    bVisual = eMode == Mode::VisualCharacter || eMode == Mode::VisualLine || eMode == Mode::VisualBlock;
    if (!bVisual)
        (void)m_sEditor.Send(Scintilla::GOTOPOS, nCaret);
    else
    {
        const Value  &sAnchor      = sModeState.aItems[1];
        const LRESULT nAnchorLine  = static_cast<LRESULT>(sAnchor.aItems[1].nInteger - 1);
        const LRESULT nAnchorStart = m_sEditor.Send(Scintilla::POSITIONFROMLINE, nAnchorLine);
        if (nAnchorLine < 0 || nAnchorStart < 0 || sAnchor.aItems[2].nInteger < 1)
            return SyncResult::FAILED;
        const LRESULT nAnchor = nAnchorStart + static_cast<LRESULT>(sAnchor.aItems[2].nInteger - 1);
        if (eMode == Mode::VisualLine)
        {
            const LRESULT nFirst    = std::min(nLine, nAnchorLine);
            const LRESULT nLast     = std::max(nLine, nAnchorLine);
            const LRESULT nFirstPos = m_sEditor.Send(Scintilla::POSITIONFROMLINE, nFirst);
            LRESULT       nEnd      = m_sEditor.Send(Scintilla::POSITIONFROMLINE, nLast + 1);
            if (nEnd < 0)
                nEnd = m_sEditor.DocumentLength();
            (void)m_sEditor.Send(
                Scintilla::SETSEL, nLine < nAnchorLine ? nEnd : nFirstPos, nLine < nAnchorLine ? nFirstPos : nEnd);
        }
        else if (eMode == Mode::VisualCharacter)
        {
            const LRESULT nEnd = sModeState.aItems[2].sString == "exclusive" && nAnchor != nCaret
                                     ? std::max(nAnchor, nCaret)
                                     : m_sEditor.Send(Scintilla::POSITIONAFTER, std::max(nAnchor, nCaret));
            (void)m_sEditor.Send(
                Scintilla::SETSEL, nCaret < nAnchor ? nEnd : nAnchor, nCaret < nAnchor ? nCaret : nEnd);
        }
        else
        {
            const LRESULT nCaretColumn  = m_sEditor.Send(Scintilla::GETCOLUMN, nCaret);
            const LRESULT nAnchorColumn = m_sEditor.Send(Scintilla::GETCOLUMN, nAnchor);
            const LRESULT nLeft         = std::min(nCaretColumn, nAnchorColumn);
            const LRESULT nRight        = std::max(nCaretColumn, nAnchorColumn);
            (void)m_sEditor.Send(Scintilla::CLEARSELECTIONS);
            for (LRESULT nRow = std::min(nLine, nAnchorLine); nRow <= std::max(nLine, nAnchorLine); ++nRow)
            {
                const LRESULT nLeftPos  = m_sEditor.Send(Scintilla::FINDCOLUMN, nRow, nLeft);
                const LRESULT nRightPos = m_sEditor.Send(Scintilla::FINDCOLUMN, nRow, nRight);
                const LRESULT nLineEnd  = m_sEditor.Send(Scintilla::GETLINEENDPOSITION, nRow);
                const LRESULT nEnd =
                    nRightPos < nLineEnd ? m_sEditor.Send(Scintilla::POSITIONAFTER, nRightPos) : nLineEnd;
                (void)m_sEditor.Send(
                    nRow == std::min(nLine, nAnchorLine) ? Scintilla::SETSELECTION : Scintilla::ADDSELECTION, nEnd,
                    nLeftPos);
            }
        }
    }
    EnsureCaretVisible();
    m_sSession.nKnownCaret        = m_sEditor.Caret();
    m_nViewAnchor                 = m_sEditor.Send(Scintilla::GETANCHOR);
    // Never acknowledge stale, skipped or partially applied snapshots.
    m_sSession.nSyncedBuffer      = nBuffer;
    m_sSession.nSyncedChangedTick = nChangedTick;
    m_sSession.nSyncedEpoch       = nEpoch;
    m_sSession.nSyncedSequence    = nSequence;
    return SyncResult::APPLIED;
}
bool Backend_NVIM::PollResponses()
{
    const ULONGLONG nDeadline = GetTickCount64() + 10;
    // Bound each timer turn even if the peer streams notifications forever.
    for (unsigned nMessages = 0; nMessages < 128; ++nMessages)
    {
        Value sResponse;
        bool  bReady = false;
        if (!ReadRpcMessage(sResponse, false, nDeadline, bReady))
            return false;
        if (!bReady)
            break;
        if (sResponse.nType == 3 && !sResponse.aItems.empty() && sResponse.aItems[0].nInteger == 2)
        {
            if (!HandleNotification(sResponse))
                return false;
            continue;
        }
        if (sResponse.nType != 3 || sResponse.aItems.size() != 4 || sResponse.aItems[0].nInteger != 1 ||
            sResponse.aItems[2].nType != 0)
            return false;
        if (m_sSession.nModeId && sResponse.aItems[1].nInteger == m_sSession.nModeId)
        {
            const Value &sMode = sResponse.aItems[3];
            if (sMode.nType != 5)
                return false;
            bool bBlockingFound = false, bModeFound = false;
            m_sSession.bInputPending = false;
            for (size_t nIndex = 0; nIndex + 1 < sMode.aItems.size(); nIndex += 2)
            {
                const Value &sKey   = sMode.aItems[nIndex];
                const Value &sValue = sMode.aItems[nIndex + 1];
                if (sKey.nType != 2)
                    return false;
                if (sKey.sString == "blocking" && sValue.nType == 4)
                {
                    bBlockingFound = true;
                    m_sSession.bInputPending |= sValue.nInteger != 0;
                }
                if (sKey.sString == "mode" && sValue.nType == 2)
                {
                    bModeFound = true;
                    m_sSession.bInputPending |= sValue.sString.starts_with("no") || sValue.sString == "c";
                }
            }
            if (!bBlockingFound || !bModeFound)
                return false;
            m_sSession.nModeId = 0;
            continue;
        }
        if (m_sSession.nCaretId && sResponse.aItems[1].nInteger == m_sSession.nCaretId)
        {
            m_sSession.nCaretId = 0;
            if (m_sSession.nKnownCaret != m_sSession.nRequestedCaret ||
                (m_bSyncSelection && m_nSelectionRevision != m_sSession.nRevision))
            {
                if (!RequestCaretSync())
                    return false;
            }
            else
            {
                m_bSyncSelection = false;
                for (const auto &sKey : m_sSession.aPendingKeys)
                    if (!SendKey(sKey))
                        return false;
                m_sSession.aPendingKeys.clear();
                if (!RequestNeovimState())
                    return false;
            }
            continue;
        }
        if (sResponse.aItems[1].nInteger != m_sSession.nStateId)
            return false;
        m_sSession.nStateId = 0;
        if (m_bMouseSelecting || m_sSession.nCaretId || m_sSession.nStateRevision != m_sSession.nRevision)
        {
            if (!RequestNeovimState())
                return false;
            continue;
        }
        // A blocking page fetch needs exclusive ownership of the response pipe.
        const auto &aState = sResponse.aItems[3].aItems;
        if (m_sSession.nModeId && aState.size() == 9 && aState[5].nInteger == 3)
        {
            m_sSession.bRefresh = true;
            continue;
        }
        const auto eResult = SyncDocument(sResponse.aItems[3]);
        if (eResult == SyncResult::FAILED)
            return false;
        if (eResult == SyncResult::RESYNC)
        {
            InvalidateSyncedRevision();
            if (!RequestNeovimState())
                return false;
            continue;
        }
        if (eResult == SyncResult::SKIPPED)
            ClearYank();
        else if (m_sYank.nTick >= 0)
            ShowYank();
        if (!FinishSave(eResult == SyncResult::APPLIED))
            return false;
    }
    return !m_sSession.bRefresh || RequestNeovimState();
}

bool Backend_NVIM::FinishSave(bool bApplied)
{
    if (m_sSession.nSaveTick < 0 || m_sSession.bSaving)
        return true;
    const auto nTick     = std::exchange(m_sSession.nSaveTick, -1);
    const auto nRevision = m_sSession.nHostRevision;
    m_sSession.bSaving   = true;
    const bool bSaved    = bApplied && nTick == m_sSession.nSyncedChangedTick && m_pSaveHandler && !HostChanged() &&
                           m_pSaveHandler(m_hWindow) && m_hWindow && !HostChanged() &&
                           nRevision == m_sSession.nHostRevision;
    m_sSession.bSaving   = false;
    static constexpr char SaveResultLua[] = R"lua(
local nBuffer, nTick, bSaved = ...
if bSaved and vim.api.nvim_buf_get_changedtick(nBuffer) == nTick then
  vim.bo[nBuffer].modified = false
elseif not bSaved then
  vim.api.nvim_err_writeln('VimPad++ could not confirm the requested save')
end
)lua";
    std::string           sArgs;
    AppendMsgPackArrayHeader(sArgs, 2);
    AppendMsgPackString(sArgs, SaveResultLua);
    AppendMsgPackArrayHeader(sArgs, 3);
    AppendMsgPackInteger(sArgs, m_sSession.nPinnedBuffer);
    AppendMsgPackInteger(sArgs, nTick);
    AppendMsgPackBoolean(sArgs, bSaved);
    unsigned nUnused = 0;
    return SendRpc("nvim_exec_lua", sArgs, nUnused, true);
}
bool Backend_NVIM::PassesKeyToHost(WPARAM nKey) const
{
    if (m_sSession.bFailed)
        return true;
    return std::any_of(
        m_aPassThroughKeys.begin(), m_aPassThroughKeys.end(),
        [nKey](const HostKey &sKey) { return sKey.Matches(nKey); });
}

bool Backend_NVIM::PrepareHostKey()
{
    if (m_sSession.bFailed)
        return true;
    const ULONGLONG nDeadline = GetTickCount64() + 5000;
    while (m_sSession.nStateId || m_sSession.nCaretId)
    {
        if (GetTickCount64() >= nDeadline || !PollResponses())
        {
            StopAndReportError(L"Could not apply pending Neovim edits before passing a shortcut to the host.");
            return false;
        }
        if (m_sSession.nStateId || m_sSession.nCaretId)
            Sleep(1);
    }
    return true;
}

bool Backend_NVIM::PrepareMouseSelection(bool &bCancelled)
{
    bCancelled                = false;
    const ULONGLONG nDeadline = GetTickCount64() + 5000;
    do
    {
        // Unlike the state Lua RPC, this fast API responds while Neovim waits
        // for input. An outstanding state request alone is not a pending command.
        std::string sArgs;
        AppendMsgPackArrayHeader(sArgs, 0);
        if (!SendRpc("nvim_get_mode", sArgs, m_sSession.nModeId))
            break;
        while (m_sSession.nModeId)
        {
            if (GetTickCount64() >= nDeadline)
                break;
            if (!PollResponses())
            {
                StopAndReportError(L"Could not prepare Neovim for mouse input.");
                return false;
            }
            if (m_sSession.nModeId)
                Sleep(1);
        }
        if (m_sSession.nModeId)
            break;
        if (m_sSession.bInputPending)
        {
            bCancelled = true;
            if (!SendKey("<Esc>") || !RequestNeovimState())
                break;
        }
        // Polling may release keys queued behind a caret sync. Check their mode
        // too, rather than blocking on a state request those keys cannot finish.
        if (!m_sSession.nStateId && !m_sSession.nCaretId && !m_sSession.bInputPending)
            return true;
    } while (GetTickCount64() < nDeadline);
    StopAndReportError(L"Could not prepare Neovim for mouse input.");
    return false;
}

bool Backend_NVIM::LoadPluginConfig()
{
    // Evaluate a separate returned table; no plugin settings are put in init.lua.
    static constexpr char PluginConfigLua[] = R"lua(
local sPath = ...
local bYank = false
local bOk, aResult = xpcall(function()
  local _, sStatError, nStatError = vim.uv.fs_stat(sPath)
  if nStatError == 'ENOENT' then return {} end
  if sStatError then error(sStatError) end
  local tConfig = dofile(sPath)
  if type(tConfig) ~= 'table' then error('vimpad.lua must return a table') end
  for sName in pairs(tConfig) do
    if sName ~= 'passthrough_keys' and sName ~= 'yank_highlight' then error('Unknown setting: ' .. tostring(sName)) end
  end
  local tYank = tConfig.yank_highlight
  if tYank == true then tYank = {} end
  if tYank ~= nil and tYank ~= false then
    if type(tYank) ~= 'table' then error('yank_highlight must be a boolean or table') end
    for sName in pairs(tYank) do
      if sName ~= 'timeout_ms' and sName ~= 'color' then error('Unknown yank_highlight setting: ' .. tostring(sName)) end
    end
    local nTimeout = tYank.timeout_ms
    if nTimeout == nil then nTimeout = 150 end
    if type(nTimeout) ~= 'number' or nTimeout % 1 ~= 0 or nTimeout < 1 or nTimeout > 60000 then
      error('yank_highlight.timeout_ms must be an integer from 1 to 60000')
    end
    local sColor = tYank.color
    if sColor == nil then sColor = '#FFD166' end
    if type(sColor) ~= 'string' or (#sColor ~= 7 and #sColor ~= 9) or not sColor:match('^#%x+$') then
      error('yank_highlight.color must be #RRGGBB or #RRGGBBAA')
    end
    -- Pack AARRGGBB for Windows, preserving the original opacity for RGB.
    local sAlpha = #sColor == 9 and sColor:sub(8) or '5A'
    local nColor = tonumber(sAlpha .. sColor:sub(2, 7), 16)
    bYank = true
    vim.api.nvim_create_autocmd('TextYankPost', {
      buffer = 0,
      callback = function(tEvent)
        if vim.v.event.operator ~= 'y' or vim.v.event.regtype == '' or vim.fn.reg_executing() ~= '' then return end
        local aFirst = vim.api.nvim_buf_get_mark(tEvent.buf, '[')
        local nLast = vim.api.nvim_buf_get_mark(tEvent.buf, ']')[1]
        local nStart, nEnd, nBlock = -1, -1, 0
        local sType = vim.v.event.regtype
        if sType == 'v' then
          local aText = vim.v.event.regcontents
          nStart = aFirst[2]
          nEnd = (#aText == 1 and nStart or 0) + #aText[#aText]
        elseif sType ~= 'V' then
          nBlock = 1
          nStart = vim.fn.virtcol("'[", true)[1] - 1
          nEnd = nStart + tonumber(sType:sub(2))
        end
        vim.rpcnotify(1, 'vimpad_yank', tEvent.buf, vim.api.nvim_buf_get_changedtick(tEvent.buf),
                      aFirst[1], nLast, nTimeout, nColor, vim.g.vimpad_view_epoch or 0, nStart, nEnd, nBlock)
      end,
    })
  end
  local aKeys = tConfig.passthrough_keys
  if aKeys == nil then return {} end
  if type(aKeys) ~= 'table' then error('passthrough_keys must be a list of key strings') end
  local nCount = 0
  for nIndex, sKey in pairs(aKeys) do
    if type(nIndex) ~= 'number' or nIndex < 1 or nIndex % 1 ~= 0 or type(sKey) ~= 'string' then
      error('passthrough_keys must be a list of key strings')
    end
    nCount = nCount + 1
  end
  for nIndex = 1, nCount do
    if aKeys[nIndex] == nil then error('passthrough_keys must not have gaps') end
  end
  return aKeys
end, debug.traceback)
return {bOk and '' or tostring(aResult), bOk and aResult or {}, bOk and bYank}
)lua";
    std::string           sArgs;
    AppendMsgPackArrayHeader(sArgs, 2);
    AppendMsgPackString(sArgs, PluginConfigLua);
    AppendMsgPackArrayHeader(sArgs, 1);
    AppendMsgPackString(sArgs, m_sPluginConfigPath);
    Value sConfig;
    if (!CallRpcAndWait("nvim_exec_lua", sArgs, sConfig) || sConfig.nType != 3 || sConfig.aItems.size() != 3 ||
        sConfig.aItems[0].nType != 2 || sConfig.aItems[1].nType != 3 || sConfig.aItems[2].nType != 4)
    {
        StopAndReportError(L"Could not read config\\vimpad.lua.");
        return false;
    }
    std::string          sError = sConfig.aItems[0].sString;
    std::vector<HostKey> aKeys;
    if (sError.empty())
        for (const auto &sValue : sConfig.aItems[1].aItems)
        {
            HostKey sKey;
            if (sValue.nType != 2 || !HostKey::Parse(sValue.sString, sKey))
            {
                sError = "Invalid passthrough key: " + sValue.sString;
                break;
            }
            aKeys.push_back(sKey);
        }
    if (!sError.empty())
    {
        int nSize = MultiByteToWideChar(CP_UTF8, 0, sError.data(), static_cast<int>(sError.size()), nullptr, 0);
        std::wstring sDetail(nSize, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, sError.data(), static_cast<int>(sError.size()), sDetail.data(), nSize);
        StopAndReportError((L"VimPad++ configuration failed (config\\vimpad.lua):\n\n" + sDetail).c_str());
        return false;
    }
    m_sYank.bEnabled   = sConfig.aItems[2].nInteger != 0;
    m_aPassThroughKeys = std::move(aKeys);
    return true;
}

BOOL Backend_NVIM::bHandle_input(HWND hWindow, UINT nMessage, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR)
{
    if (m_sYank.nExpires || m_sYank.nTick >= 0)
    {
        if (nMessage == WM_KILLFOCUS || nMessage == WM_SIZE || nMessage == WM_MOUSEWHEEL || nMessage == WM_HSCROLL ||
            nMessage == WM_VSCROLL || nMessage == Scintilla::SETDOCPOINTER ||
            (m_sYank.nExpires && nMessage == WM_TIMER && wParam == m_sSession.nTimer &&
             (GetTickCount64() >= m_sYank.nExpires || GetFocus() != hWindow || YankArea() != m_sYank.sArea)))
            ClearYank();
    }
    if (m_sJump.nToken)
    {
        if (nMessage == WM_LBUTTONDOWN)
        {
            ClearJump(true);
            m_bMouseCancelled = true;
            return TRUE;
        }
        // Always validate on a key. While idle, limit viewport rescans to
        // changes that can escape direct events, e.g. a fold in another view.
        const bool bCheck =
            nMessage == WM_TIMER && wParam == m_sSession.nTimer && GetTickCount64() >= m_sJump.nNextCheck;
        if (bCheck)
            m_sJump.nNextCheck = GetTickCount64() + 100;
        if (nMessage == WM_KILLFOCUS || nMessage == WM_SIZE || nMessage == WM_MOUSEWHEEL || nMessage == WM_HSCROLL ||
            nMessage == WM_VSCROLL || nMessage == Scintilla::SETDOCPOINTER || (bCheck && !JumpValid()))
            ClearJump(true);
    }
    if (nMessage == WM_LBUTTONDOWN && !(wParam & MK_CONTROL) && !(GetKeyState(VK_MENU) & 0x8000) && !m_sSession.bFailed)
    {
        // Drain pre-gesture edits before Scintilla chooses positions in the text.
        if (!PrepareMouseSelection(m_bMouseCancelled) || m_bMouseCancelled)
            return TRUE;
        m_bMouseSelecting = true;
        ++m_sSession.nRevision;
    }
    if (m_bMouseCancelled && (nMessage == WM_MOUSEMOVE || nMessage == WM_LBUTTONUP || nMessage == WM_CAPTURECHANGED))
    {
        if (nMessage != WM_MOUSEMOVE)
            m_bMouseCancelled = false;
        return TRUE;
    }
    if (m_bMouseSelecting && (nMessage == WM_LBUTTONDOWN || nMessage == WM_MOUSEMOVE || nMessage == WM_LBUTTONUP ||
                              nMessage == WM_CAPTURECHANGED))
    {
        ++m_nMouseDepth;
        if (nMessage == WM_LBUTTONUP || nMessage == WM_CAPTURECHANGED)
            m_bMouseFinishing = true;
        // Sample after Scintilla handles the mouse, also in the standalone host
        // where SCN_UPDATEUI is not forwarded. ReleaseCapture can reenter here.
        DefSubclassProc(hWindow, nMessage, wParam, lParam);
        --m_nMouseDepth;
        if (!m_nMouseDepth && m_bMouseFinishing)
            FinishMouseSelection();
        return TRUE;
    }
    if (nMessage == Scintilla::SETMODEVENTMASK)
        m_sSession.bVerifyText = true;
    if (nMessage == WM_KILLFOCUS)
        m_bPassThroughKey = false;
    if (nMessage == WM_KEYDOWN || nMessage == WM_SYSKEYDOWN)
    {
        m_bPassThroughKey  = PassesKeyToHost(wParam);
        m_nPassThroughScan = lParam & 0x00ff0000;
        if (m_bPassThroughKey)
        {
            m_nSuppressedChar = -1;
            return FALSE;
        }
    }
    if ((nMessage == WM_CHAR || nMessage == WM_SYSCHAR) && m_bPassThroughKey &&
        (lParam & 0x00ff0000) == m_nPassThroughScan)
        return FALSE;
    if (nMessage == CaretVisibilityMessage)
    {
        PositionCommandBar();
        // Scintilla may defer rewrapping after a resize/zoom until painting.
        UpdateWindow(hWindow);
        EnsureCaretVisible();
        return TRUE;
    }
    // The subclass runs before Scintilla handles layout/zoom. Check the final
    // geometry on the next message, without interfering with ordinary scrolling.
    if (nMessage == WM_SIZE || nMessage == WM_SETFONT || nMessage == Scintilla::SETZOOM ||
        nMessage == Scintilla::ZOOMIN || nMessage == Scintilla::ZOOMOUT ||
        (nMessage == WM_MOUSEWHEEL && (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL)))
        PostMessageW(hWindow, CaretVisibilityMessage, 0, 0);
    if (nMessage == WM_TIMER && wParam == m_sSession.nTimer && m_sSession.nTimer)
    {
        if (!m_sSession.bSaving && !PollResponses())
            StopAndReportError(L"Neovim communication failed.");
        return TRUE;
    }
    else if ((nMessage == WM_CHAR || nMessage == WM_KEYDOWN) && !m_sSession.bFailed)
    {
        // ScopedTimer sTimer("Handle input message");
        std::string sKey;
        if (nMessage == WM_KEYDOWN)
        {
            m_nSuppressedChar   = -1;
            const bool bControl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool bShift   = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool bAlt     = (GetKeyState(VK_MENU) & 0x8000) != 0;
            if (wParam == VK_ESCAPE && !bControl && !bAlt && !bShift)
            {
                sKey              = "<Esc>";
                m_nSuppressedChar = 27;
            }
            else if (bControl && !bAlt && wParam >= 'A' && wParam <= 'Z')
            {
                sKey              = std::string("<C-") + static_cast<char>('a' + wParam - 'A') + ">";
                m_nSuppressedChar = static_cast<int>(wParam - 'A' + 1);
            }
            else if (
                bControl && !bAlt &&
                (wParam == VK_RETURN || wParam == VK_BACK || wParam == VK_TAB || wParam == VK_SPACE))
            {
                const char *pName = wParam == VK_RETURN ? "CR"
                                    : wParam == VK_BACK ? "BS"
                                    : wParam == VK_TAB  ? "Tab"
                                                        : "Space";
                sKey              = std::string("<C-") + pName + ">";
                m_nSuppressedChar = wParam == VK_RETURN ? 10 : wParam == VK_BACK ? 127 : wParam == VK_TAB ? 9 : 0;
            }
            else
            {
                const char *pName = nullptr;
                switch (wParam)
                {
                case VK_LEFT:
                    pName = "Left";
                    break;
                case VK_RIGHT:
                    pName = "Right";
                    break;
                case VK_UP:
                    pName = "Up";
                    break;
                case VK_DOWN:
                    pName = "Down";
                    break;
                case VK_DELETE:
                    pName = "Del";
                    break;
                case VK_HOME:
                    pName = "Home";
                    break;
                case VK_END:
                    pName = "End";
                    break;
                case VK_PRIOR:
                    pName = "PageUp";
                    break;
                case VK_NEXT:
                    pName = "PageDown";
                    break;
                case VK_INSERT:
                    pName = "Insert";
                    break;
                default:
                    break;
                }
                if (pName)
                {
                    sKey = "<";
                    if (bControl)
                        sKey += "C-";
                    if (bShift)
                        sKey += "S-";
                    sKey += pName;
                    sKey += ">";
                }
                else if (wParam >= VK_F1 && wParam <= VK_F12)
                {
                    sKey = "<";
                    if (bControl)
                        sKey += "C-";
                    if (bShift)
                        sKey += "S-";
                    sKey += "F" + std::to_string(wParam - VK_F1 + 1) + ">";
                }
                else
                {
                    // TranslateMessage has already queued any WM_CHAR. Consume the
                    // keydown so Scintilla cannot act before that character arrives.
                    return TRUE;
                }
            }
        }
        else if (m_nSuppressedChar == static_cast<int>(wParam))
        {
            m_nSuppressedChar = -1;
            return TRUE;
        }
        else if (wParam == 27)
            sKey = "<Esc>";
        else if (wParam == 13)
            sKey = "<CR>";
        else if (wParam == 8)
            sKey = "<BS>";
        else if (wParam == 9)
            sKey = "<Tab>";
        else if (wParam >= 1 && wParam <= 26)
            sKey = std::string("<C-") + static_cast<char>('a' + wParam - 1) + ">";
        else if (wParam == '<')
            sKey = "<lt>";
        else if (wParam < 128)
            sKey.assign(1, static_cast<char>(wParam));
        else
        {
            wchar_t nChar = static_cast<wchar_t>(wParam);
            char    aUtf8[4];
            int     nBytes = WideCharToMultiByte(CP_UTF8, 0, &nChar, 1, aUtf8, sizeof(aUtf8), nullptr, nullptr);
            if (nBytes <= 0)
            {
                return TRUE;
            }
            sKey.assign(aUtf8, nBytes);
        }
        const bool bDocumentChanged = m_sEditor.Send(Scintilla::GETDOCPOINTER) != m_sSession.nDocument || HostChanged();
        if (bDocumentChanged)
        {
            // Drain outstanding replies before the blocking host upload. Keep
            // queued input for replay against the authoritative host revision.
            auto aPending   = std::exchange(m_sSession.aPendingKeys, {});
            bool bCancelled = false;
            if (!PrepareMouseSelection(bCancelled))
                return TRUE;
            std::string sText = GetEditorText();
            if (!ContainsNoNulBytes(sText))
            {
                StopAndReportError(L"VimPad++ cannot synchronize NUL bytes.");
                return TRUE;
            }
            LRESULT nPosition = m_sEditor.Caret();
            LRESULT nLine     = m_sEditor.Send(Scintilla::LINEFROMPOSITION, nPosition);
            LRESULT nColumn   = nPosition - m_sEditor.LineStart(nPosition);
            if (!SyncNeovim(sText, nLine, nColumn))
            {
                StopAndReportError(L"Could not synchronize the document with Neovim.");
                return TRUE;
            }

            for (const auto &sPending : aPending)
                if (!SendKey(sPending))
                {
                    StopAndReportError(L"Could not replay pending input.");
                    return TRUE;
                }
            m_sSession.nDocument   = m_sEditor.Send(Scintilla::GETDOCPOINTER);
            m_sSession.nKnownCaret = nPosition;
        }
        if (sKey == "<Esc>")
            ClearJump(false);
        ++m_sSession.nRevision;
        if (m_sSession.nCaretId)
        {
            m_sSession.aPendingKeys.push_back(sKey);
            return TRUE;
        }
        if (!SendKey(sKey))
        {
            StopAndReportError(L"Neovim communication failed.");
            return TRUE;
        }
        if (!RequestNeovimState())
        {
            StopAndReportError(L"Neovim communication failed.");
            return TRUE;
        }
        if (!m_sSession.nTimer)
        {
            if (SetTimer(hWindow, NeovimResponseTimerId, 10, nullptr))
                m_sSession.nTimer = NeovimResponseTimerId;
        }
        if (!m_sSession.nTimer)
            StopAndReportError(L"Could not start the Neovim response timer.");
        return TRUE;
    }
    return FALSE;
}
BOOL Backend_NVIM::Install()
{
    m_nOriginalCaretStyle   = m_sEditor.Send(Scintilla::GETCARETSTYLE);
    m_nOriginalCaretPeriod  = m_sEditor.Send(Scintilla::GETCARETPERIOD);
    m_sSession.nDocument    = m_sEditor.Send(Scintilla::GETDOCPOINTER);
    const std::string sText = GetEditorText();
    if (!ContainsNoNulBytes(sText))
    {
        StopAndReportError(L"VimPad++ cannot synchronize NUL bytes.");
        SetLastError(ERROR_NOT_SUPPORTED);
        return FALSE;
    }
    if (!StartNeovimProcess())
    {
        StopAndReportError(
            L"Could not start bundled Neovim. Check that neovim\\bin\\nvim.exe "
            L"is installed beside the plugin.");
        SetLastError(ERROR_PROCESS_ABORTED);
        return FALSE;
    }
    if (!CreateCommandBar())
    {
        StopAndReportError(L"Could not create the Neovim command bar.");
        return FALSE;
    }
    if (!AttachUi())
    {
        StopAndReportError(
            L"Could not attach the Neovim user interface. Check your config and that neovim\\vim-motions-init.lua "
            L"exists. Startup may have timed out.");
        return FALSE;
    }
    std::string sArgs;
    AppendMsgPackArrayHeader(sArgs, 1);
    AppendMsgPackString(sArgs, "get(g:, 'vim_motions_startup_error', 'Plugin startup script did not run')");
    Value sStartupError;
    if (!CallRpcAndWait("nvim_eval", sArgs, sStartupError) || sStartupError.nType != 2)
    {
        StopAndReportError(L"Could not check Neovim startup. Check your config for errors or a startup timeout.");
        return FALSE;
    }
    if (!sStartupError.sString.empty())
    {
        int          nSize    = MultiByteToWideChar(CP_UTF8, 0, sStartupError.sString.c_str(), -1, nullptr, 0);
        std::wstring sMessage = L"Neovim configuration failed:\n\n";
        if (nSize > 0)
        {
            std::wstring sDetail(static_cast<size_t>(nSize), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, sStartupError.sString.c_str(), -1, sDetail.data(), nSize);
            sDetail.pop_back();
            sMessage += sDetail;
        }
        StopAndReportError(sMessage.c_str());
        return FALSE;
    }
    if (!LoadPluginConfig())
        return FALSE;
    LRESULT nPosition      = m_sEditor.Caret();
    m_sSession.nKnownCaret = nPosition;
    m_nViewAnchor          = m_sEditor.Send(Scintilla::GETANCHOR);
    LRESULT nLine          = m_sEditor.Send(Scintilla::LINEFROMPOSITION, nPosition);
    LRESULT nColumn        = nPosition - m_sEditor.LineStart(nPosition);
    if (!SyncNeovim(sText, nLine, nColumn))
    {
        StopAndReportError(L"Neovim initialization failed or timed out.");
        SetLastError(ERROR_INVALID_DATA);
        return FALSE;
    }
    (void)m_sEditor.Send(Scintilla::SETCARETSTYLE, Scintilla::CARETSTYLE_BLOCK);
    (void)m_sEditor.Send(Scintilla::SETCARETPERIOD, 0);
    m_sSession.eMode = Mode::Normal;
    if (!SetTimer(m_hWindow, NeovimResponseTimerId, 10, nullptr))
    {
        StopAndReportError(L"Could not start the Neovim response timer.");
        return FALSE;
    }
    m_sSession.nTimer = NeovimResponseTimerId;
    return TRUE;
}
BOOL Backend_NVIM::Uninstall()
{
    StopNeovimProcess();
    (void)m_sEditor.Send(Scintilla::SETCARETSTYLE, m_nOriginalCaretStyle);
    (void)m_sEditor.Send(Scintilla::SETCARETPERIOD, m_nOriginalCaretPeriod);
    return TRUE;
}

void Backend_NVIM::SuspendView()
{
    ClearYank();
    ClearJump(true);
    if (!m_hWindow)
        return;
    if (m_sSession.nTimer)
        KillTimer(m_hWindow, m_sSession.nTimer);
    m_sSession.nTimer = 0;
    if (m_hCommandBar)
        DestroyWindow(m_hCommandBar);
    m_hCommandBar = nullptr;
    if (m_bScrollPastEnd)
        (void)m_sEditor.Send(Scintilla::SETENDATLASTLINE, m_bOriginalEndAtLastLine);
    m_bScrollPastEnd = false;
    (void)m_sEditor.Send(Scintilla::SETCARETSTYLE, m_nOriginalCaretStyle);
    (void)m_sEditor.Send(Scintilla::SETCARETPERIOD, m_nOriginalCaretPeriod);
    m_bPassThroughKey = false;
    m_nSuppressedChar = -1;
    m_bMouseSelecting = false;
    m_bMouseFinishing = false;
    m_bMouseCancelled = false;
    m_hWindow         = nullptr;
    m_sEditor         = EditorText(nullptr);
}

bool Backend_NVIM::ResumeView(HWND hWindow)
{
    m_sSession.bVerifyText = true;
    m_hWindow              = hWindow;
    m_sEditor              = EditorText(hWindow);
    m_nOriginalCaretStyle  = m_sEditor.Send(Scintilla::GETCARETSTYLE);
    m_nOriginalCaretPeriod = m_sEditor.Send(Scintilla::GETCARETPERIOD);
    if (m_sSession.bFailed)
        return true;
    if (!CreateCommandBar())
        return false;
    // Ignore yanks left in the pipe by the previous view, even when the
    // document and changedtick still match. Do not wait on a pending motion.
    if (m_sYank.bEnabled)
    {
        std::string sArgs;
        AppendMsgPackArrayHeader(sArgs, 2);
        AppendMsgPackString(sArgs, "vimpad_view_epoch");
        AppendMsgPackInteger(sArgs, ++m_sYank.nViewEpoch);
        unsigned nUnused = 0;
        if (!SendRpc("nvim_set_var", sArgs, nUnused, true))
            return false;
    }
    const bool bInsert = m_sSession.eMode == Mode::Insert || m_sSession.eMode == Mode::Replace;
    (void)m_sEditor.Send(Scintilla::SETCARETSTYLE, bInsert ? Scintilla::CARETSTYLE_LINE : Scintilla::CARETSTYLE_BLOCK);
    (void)m_sEditor.Send(Scintilla::SETCARETPERIOD, bInsert ? m_nOriginalCaretPeriod : 0);
    if (!SetTimer(hWindow, NeovimResponseTimerId, 10, nullptr))
        return false;
    m_sSession.nTimer         = NeovimResponseTimerId;
    m_sSession.bApplyingState = true;
    (void)m_sEditor.Send(Scintilla::SETSEL, m_nViewAnchor, m_sSession.nKnownCaret);
    UpdateCommandBar();
    m_sSession.bApplyingState = false;
    return true;
}

bool Backend_NVIM::CreateCommandBar()
{
    m_hCommandBar = CreateWindowExW(
        0, L"STATIC", L"", WS_CHILD | WS_BORDER | SS_LEFT | SS_NOPREFIX, 0, 0, 0, 0, m_hWindow, nullptr,
        GetModuleHandleW(nullptr), nullptr);
    if (!m_hCommandBar)
        return false;
    SendMessageW(m_hCommandBar, WM_SETFONT, SendMessageW(m_hWindow, WM_GETFONT, 0, 0), FALSE);
    return true;
}
