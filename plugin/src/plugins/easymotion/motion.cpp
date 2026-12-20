#include "motion.h"
#include <algorithm>
#include <deque>
namespace EasyMotion
{
void Motion::Begin(const std::vector<Target> &aTargets)
{
    constexpr std::string_view Keys = "hklyuiopnm,qwertzxcvbasdgjf;";
    Clear();
    // Expand the last shortest labels first, keeping nearby jumps short.
    std::deque<std::string> aLevel;
    for (char ch : Keys)
        aLevel.emplace_back(1, ch);
    while (m_aHints.size() < aTargets.size())
    {
        const size_t nRemaining = aTargets.size() - m_aHints.size();
        const size_t nExpand =
            nRemaining <= aLevel.size() ? 0 : (nRemaining - aLevel.size() + Keys.size() - 2) / (Keys.size() - 1);
        const size_t nKeep = std::min(nRemaining, aLevel.size() - std::min(nExpand, aLevel.size()));
        for (size_t i = 0; i < nKeep; ++i)
        {
            m_aHints.push_back({aTargets[m_aHints.size()], std::move(aLevel.front())});
            aLevel.pop_front();
        }
        if (m_aHints.size() == aTargets.size())
            break;
        const auto nParents = aLevel.size();
        for (size_t i = 0; i < nParents; ++i)
        {
            for (char ch : Keys)
                aLevel.push_back(aLevel.front() + ch);
            aLevel.pop_front();
        }
    }
}
Result Motion::Key(std::string_view sKey, Target &sDestination)
{
    std::erase_if(m_aHints, [&](const Hint &sHint) { return sKey.size() != 1 || !sHint.sLabel.starts_with(sKey); });
    if (m_aHints.empty())
        return Result::CANCELLED;
    if (m_aHints.front().sLabel.size() == 1)
    {
        sDestination = m_aHints.front().sTarget;
        Clear();
        return Result::SELECTED;
    }
    for (auto &sHint : m_aHints)
        sHint.sLabel.erase(0, 1);
    return Result::PENDING;
}
} // namespace EasyMotion
