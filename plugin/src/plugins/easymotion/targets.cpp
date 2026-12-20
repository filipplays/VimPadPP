#include "targets.h"
#include "ScintillaMessages.h"
#include "editor_text.h"
#include <algorithm>
namespace EasyMotion
{
View Collect(HWND hEditor, HWND hBar, int64_t nRow, int nDirection)
{
    using namespace Scintilla;
    EditorText sEditor(hEditor);
    View       sView{MeasureEditor(hEditor, hBar), {}};
    if (!sView.nLineHeight)
        return {};
    const auto nFirst    = sEditor.Send(GETFIRSTVISIBLELINE);
    const auto nLast     = nFirst + sEditor.Send(LINESONSCREEN);
    const auto nCount    = sEditor.Send(GETLINECOUNT);
    LRESULT    nPrevious = -1;
    for (auto i = nFirst; i <= nLast; ++i)
    {
        const auto nLine = sEditor.Send(DOCLINEFROMVISIBLE, i);
        if (nLine < 0 || nLine >= nCount || nLine == nPrevious)
            continue;
        nPrevious = nLine;
        if ((nDirection > 0 ? nLine + 1 <= nRow : nLine + 1 >= nRow) || !sEditor.Send(GETLINEVISIBLE, nLine))
            continue;
        const auto nPosition = sEditor.Send(GETLINEINDENTPOSITION, nLine);
        if (nPosition < 0 || nPosition >= sEditor.Send(GETLINEENDPOSITION, nLine))
            continue;
        const int nX = static_cast<int>(sEditor.Send(POINTXFROMPOSITION, 0, nPosition)) - sView.nLeft;
        const int nY = static_cast<int>(sEditor.Send(POINTYFROMPOSITION, 0, nPosition));
        if (nX < 0 || nY < 0 || nX + sView.nCellWidth > sView.nWidth || nY + sView.nLineHeight > sView.nHeight)
            continue;
        sView.aTargets.push_back({nLine + 1, nPosition - sEditor.Send(POSITIONFROMLINE, nLine), nX, nY});
    }
    if (nDirection < 0)
        std::reverse(sView.aTargets.begin(), sView.aTargets.end());
    return sView;
}
} // namespace EasyMotion
