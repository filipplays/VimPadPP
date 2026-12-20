#pragma once

#include "../../plugins/easymotion/overlay.h"
#include "../common/backend_common.h"
#include "../common/editor_text.h"
#include "../common/host_key.h"
#include "line_update.h"
#include "msgpack_frame.h"
#include "msgpack_value.h"

#include <cstdint>
#include <string>
#include <vector>
#include <windows.h>

class Backend_NVIM : public Backend
{
  public:
    explicit Backend_NVIM(HWND hWindow, bool (*pSaveHandler)(HWND))
        : Backend(hWindow), m_sEditor(hWindow), m_pSaveHandler(pSaveHandler)
    {
    }
    BOOL Install() override;
    BOOL Uninstall() override;
    void OnCaretMoved(LRESULT nPosition) override;
    bool PassesKeyToHost(WPARAM nKey) const override;
    bool PrepareHostKey() override;
    void SetFailureHandler(void (*pHandler)(void *), void *pContext)
    {
        m_pFailureHandler = pHandler;
        m_pFailureContext = pContext;
    }
    void OnModified();
    void SuspendView();
    bool ResumeView(HWND hWindow);

    BOOL bHandle_input(HWND hWindow, UINT nMessage, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR) override;

  private:
    static constexpr UINT_PTR NeovimResponseTimerId  = 0x4E56494D;
    static constexpr UINT     CaretVisibilityMessage = WM_APP + 0x4E56;
    enum class Mode : char
    {
        Normal          = 'n',
        Insert          = 'i',
        Replace         = 'R',
        VisualCharacter = 'v',
        VisualLine      = 'V',
        VisualBlock     = '\x16'
    };
    using Value = MsgPack::Value;
    struct Session
    {
        LRESULT                  nDocument = 0;
        HANDLE                   hProcess  = nullptr;
        HANDLE                   hInput    = nullptr;
        HANDLE                   hOutput   = nullptr;
        unsigned                 nId       = 0;
        std::vector<std::string> aBlocks;
        size_t                   nLength          = 0;
        uint64_t                 nHostRevision    = 0;
        uint64_t                 nAppliedRevision = 0;
        bool                     bVerifyText      = true;
        bool                     bRefresh         = false;
        int64_t                  nPinnedBuffer    = -1;
        int64_t                  nSaveTick        = -1;
        bool                     bSaving          = false;
        std::string              sEol;
        bool                     bFailed = false;
        std::string              sIncoming;
        MsgPackFrame             sIncomingFrame;
        int64_t                  nSyncedBuffer      = -1;
        int64_t                  nSyncedChangedTick = -1;
        int64_t                  nSyncedEpoch       = -1;
        int64_t                  nSyncedSequence    = -1;
        unsigned                 nStateId           = 0;
        unsigned                 nRevision          = 0;
        unsigned                 nStateRevision     = 0;
        unsigned                 nCaretId           = 0;
        unsigned                 nModeId            = 0;
        bool                     bInputPending      = false;
        UINT_PTR                 nTimer             = 0;
        LRESULT                  nKnownCaret        = 0;
        LRESULT                  nRequestedCaret    = 0;
        bool                     bApplyingState     = false;

        Mode                     eMode = Mode::Normal;
        std::vector<std::string> aPendingKeys;
    };
    enum class SyncResult
    {
        APPLIED,
        SKIPPED,
        RESYNC,
        FAILED
    };
    struct Yank
    {
        bool          bEnabled   = false;
        int64_t       nViewEpoch = 0;
        EditorOverlay sOverlay;
        EditorArea    sArea;
        int64_t       nTick = -1, nFirst = 0, nLast = 0;
        // Linewise uses -1. Otherwise [start,end) in bytes or block columns.
        int64_t       nStart = -1, nEnd = -1;
        bool          bBlock   = false;
        DWORD         nColor   = 0;
        ULONGLONG     nTimeout = 0, nExpires = 0;
    } m_sYank;
    void       ClearYank();
    EditorArea YankArea(std::vector<RECT> *pRows = nullptr);
    void       ShowYank();
    struct Jump
    {
        EasyMotion::Motion  sMotion;
        EasyMotion::View    sView;
        EasyMotion::Overlay sOverlay;
        int64_t             nToken = 0, nRow = 0;
        int                 nDirection = 0;
        LRESULT             nCaret     = 0;
        uint64_t            nRevision  = 0;
        ULONGLONG           nNextCheck = 0;
    } m_sJump;
    int64_t    m_nNextToken = 0;
    bool       HandleRequest(const Value &sRequest, ULONGLONG nDeadline);
    bool       JumpValid();
    void       ClearJump(bool bInterrupt);
    Session    m_sSession;
    EditorText m_sEditor;
    bool (*m_pSaveHandler)(HWND)           = nullptr;
    void (*m_pFailureHandler)(void *)      = nullptr;
    void                *m_pFailureContext = nullptr;
    HWND                 m_hCommandBar     = nullptr;
    std::string          m_sCommandPrefix;
    std::string          m_sCommandText;
    std::string          m_sMessage;
    size_t               m_nCommandPosition   = 0;
    bool                 m_bCommandVisible    = false;
    bool                 m_bMouseSelecting    = false;
    bool                 m_bMouseFinishing    = false;
    bool                 m_bMouseCancelled    = false;
    unsigned             m_nMouseDepth        = 0;
    bool                 m_bSyncSelection     = false;
    unsigned             m_nSelectionRevision = 0;
    LRESULT              m_nSelectionAnchor   = 0;
    LRESULT              m_nViewAnchor        = 0;
    int                  m_nSuppressedChar    = -1;
    bool                 m_bPassThroughKey    = false;
    LPARAM               m_nPassThroughScan   = 0;
    std::string          m_sPluginConfigPath;
    std::vector<HostKey> m_aPassThroughKeys;
    LRESULT              m_nOriginalCaretStyle    = 0;
    LRESULT              m_nOriginalCaretPeriod   = 0;
    bool                 m_bScrollPastEnd         = false;
    bool                 m_bOriginalEndAtLastLine = true;
    void                 CloseHandleAndReset(HANDLE &hHandle);
    void                 StopNeovimProcess();
    void                 AppendBigEndianBytes(std::string &sData, uint64_t nValue, int nBytes);
    void                 AppendMsgPackString(std::string &sData, const std::string &sValue);
    bool                 AppendMsgPackArrayHeader(std::string &sData, size_t nSize);
    void                 AppendMsgPackInteger(std::string &sData, int64_t nValue);
    void                 AppendMsgPackBoolean(std::string &sData, bool bValue);
    bool                 SendRpc(
        const std::string &sMethod, const std::string &sArguments, unsigned &nId, bool bNotification = false,
        ULONGLONG nDeadline = 0);
    bool        ReadRpcMessage(Value &sResponse, bool bWait, ULONGLONG nDeadline, bool &bReady);
    bool        CallRpcAndWait(const std::string &sMethod, const std::string &sArguments, Value &sResult);
    bool        AttachUi();
    bool        CreateCommandBar();
    bool        HandleNotification(const Value &sNotification);
    void        UpdateCommandBar();
    void        PositionCommandBar();
    void        EnsureCaretVisible();
    std::string BuildStateArguments(bool bAcceptCurrent = false);
    bool        RequestNeovimState();
    bool        SyncNeovim(const std::string &sText, LRESULT nLine, LRESULT nColumn);
    bool        RequestCaretSync();
    void        FinishMouseSelection();
    bool        PrepareMouseSelection(bool &bCancelled);
    bool        SendKey(const std::string &sKey);
    std::string GetEditorText();
    bool        ContainsNoNulBytes(const std::string &sText);
    bool        HostChanged();
    void        ReplaceMirror(size_t nStart, size_t nEnd, const std::string &sText, size_t nOffset, size_t nLength);
    bool        FinishSave(bool bApplied);
    SyncResult  ReadSnapshot(int64_t nTick, int64_t nLines, std::string &sText);
    std::string RestoreDocumentLineEndings(const std::string &sText);
    std::string DocumentLineEnding();
    void        InvalidateSyncedRevision();
    bool        ApplyTextReplacement(size_t nStart, size_t nEnd, const std::string &sText);
    bool        StartNeovimProcess();
    bool        LoadPluginConfig();
    void        StopAndReportError(const wchar_t *pMessage);
    SyncResult  SyncDocument(const Value &sResult);
    bool        PollResponses();
};
