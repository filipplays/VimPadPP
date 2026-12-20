#pragma once
#include "targets.h"
namespace EasyMotion
{
class Overlay : public EditorOverlay
{
  public:
    bool Draw(HWND hEditor, const View &sView, const std::vector<Hint> &aHints);
};
} // namespace EasyMotion
