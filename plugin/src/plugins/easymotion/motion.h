#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace EasyMotion
{
struct Target
{
    int64_t nRow, nColumn;
    int     nX, nY;
    bool    operator==(const Target &) const = default;
};
struct Hint
{
    Target      sTarget;
    std::string sLabel;
};
enum class Result
{
    CANCELLED,
    PENDING,
    SELECTED
};
class Motion
{
  public:
    void                     Begin(const std::vector<Target> &aTargets);
    Result                   Key(std::string_view sKey, Target &sDestination);
    const std::vector<Hint> &Hints() const { return m_aHints; }
    void                     Clear() { m_aHints.clear(); }

  private:
    std::vector<Hint> m_aHints;
};
} // namespace EasyMotion
