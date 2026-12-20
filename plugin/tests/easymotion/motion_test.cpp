#include "motion.h"
#include <cassert>
#include <iostream>
#include <set>

int main()
{
    using namespace EasyMotion;
    Motion sMotion;
    Target sDestination{};
    for (size_t nCount : {0, 1, 28, 29, 785})
    {
        std::vector<Target> aTargets;
        for (size_t i = 0; i < nCount; ++i)
            aTargets.push_back({static_cast<int64_t>(i + 1), 0, 1, 2});
        sMotion.Begin(aTargets);
        auto aHints = sMotion.Hints();
        assert(aHints.size() == nCount);
        std::set<std::string> aLabels;
        for (const auto &sHint : aHints)
        {
            assert(!sHint.sLabel.empty() && aLabels.insert(sHint.sLabel).second);
            sMotion.Begin(aTargets);
            for (size_t i = 0; i < sHint.sLabel.size(); ++i)
                assert(
                    sMotion.Key(sHint.sLabel.substr(i, 1), sDestination) ==
                    (i + 1 == sHint.sLabel.size() ? Result::SELECTED : Result::PENDING));
            assert(sDestination == sHint.sTarget && sMotion.Hints().empty());
        }
        if (nCount == 28)
        {
            std::string sOrder;
            for (const auto &sHint : aHints)
                sOrder += sHint.sLabel;
            assert(sOrder == "hklyuiopnm,qwertzxcvbasdgjf;");
        }
        if (nCount == 29)
            assert(aHints[26].sLabel == "f" && aHints[27].sLabel == ";h" && aHints[28].sLabel == ";k");
        if (nCount == 1)
            assert(aHints[0].sLabel == "h");
        for (auto sKey : {"?", "\x1b", "hk", ""})
        {
            sMotion.Begin(aTargets);
            assert(sMotion.Key(sKey, sDestination) == Result::CANCELLED && sMotion.Hints().empty());
        }
    }
    std::cout << "EasyMotion label tests passed\n";
}
