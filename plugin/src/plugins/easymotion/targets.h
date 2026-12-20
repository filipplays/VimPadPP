#pragma once
#include "editor_overlay.h"
#include "motion.h"
namespace EasyMotion
{
struct View : EditorArea
{
    std::vector<Target> aTargets;
    bool                operator==(const View &) const = default;
};
View Collect(HWND hEditor, HWND hBar, int64_t nRow, int nDirection);
} // namespace EasyMotion
