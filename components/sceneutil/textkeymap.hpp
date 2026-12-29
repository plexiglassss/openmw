#ifndef OPENMW_COMPONENTS_SCENEUTIL_TEXTKEYMAP
#define OPENMW_COMPONENTS_SCENEUTIL_TEXTKEYMAP

#include <algorithm>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include <components/misc/combinedperformance.hpp>

namespace SceneUtil
{
    class TextKeyMap
    {
    public:
        using ConstIterator = std::multimap<float, std::string>::const_iterator;

        auto begin() const noexcept { return mTextKeyByTime.begin(); }

        auto end() const noexcept { return mTextKeyByTime.end(); }

        auto rbegin() const noexcept { return mTextKeyByTime.rbegin(); }

        auto rend() const noexcept { return mTextKeyByTime.rend(); }

        auto lowerBound(float time) const { return mTextKeyByTime.lower_bound(time); }

        auto upperBound(float time) const { return mTextKeyByTime.upper_bound(time); }

        void emplace(float time, std::string&& textKey)
        {
            const auto separator = textKey.find(": ");
            if (separator != std::string::npos)
            {
                const auto group = mGroups.emplace(textKey.substr(0, separator)).first;
                if (Misc::useAnimationQueries())
                {
                    auto& span = mGroupTimes.try_emplace(*group, time, time).first->second;
                    span.first = std::min(span.first, time);
                    span.second = std::max(span.second, time);
                }
            }

            mTextKeyByTime.emplace(time, std::move(textKey));
        }

        bool empty() const noexcept { return mTextKeyByTime.empty(); }

        auto findGroupStart(std::string_view groupName) const
        {
            const auto [first, last] = groupRange(groupName);
            const auto found = std::find_if(first, last, IsGroupStart{ groupName });
            return found == last ? end() : found;
        }

        auto reverseGroupRange(std::string_view groupName) const
        {
            const auto [first, last] = groupRange(groupName);
            return std::make_pair(std::make_reverse_iterator(last), std::make_reverse_iterator(first));
        }

        ConstIterator findPrefix(std::string_view prefix) const
        {
            const auto separator = prefix.find(": ");
            const auto [first, last] = separator == std::string_view::npos
                ? std::make_pair(begin(), end()) : groupRange(prefix.substr(0, separator));
            const auto found = std::find_if(first, last, [prefix](const auto& key) {
                return key.second.starts_with(prefix);
            });
            return found == last ? end() : found;
        }

        bool hasGroupStart(std::string_view groupName) const { return mGroups.count(groupName) > 0; }

        const std::set<std::string, std::less<>>& getGroups() const { return mGroups; }

    private:
        // Only narrow the scan. Both ends include all ties, and interleaved or duplicate
        // groups keep their original chronological order. The index belongs to this
        // source, so replacing an actor's animations never reuses old event times.
        std::pair<ConstIterator, ConstIterator> groupRange(std::string_view groupName) const
        {
            if (!Misc::useAnimationQueries() || groupName.find(": ") != std::string_view::npos)
                return { begin(), end() };
            const auto it = mGroupTimes.find(groupName);
            if (it == mGroupTimes.end())
                return { end(), end() };
            return { lowerBound(it->second.first), upperBound(it->second.second) };
        }

        struct IsGroupStart
        {
            std::string_view mGroupName;

            bool operator()(const std::multimap<float, std::string>::value_type& value) const
            {
                return value.second.starts_with(mGroupName) && value.second.compare(mGroupName.size(), 2, ": ") == 0;
            }
        };

        std::set<std::string, std::less<>> mGroups;
        std::map<std::string, std::pair<float, float>, std::less<>> mGroupTimes;
        std::multimap<float, std::string> mTextKeyByTime;
    };
}

#endif
