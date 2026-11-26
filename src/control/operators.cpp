#include "control/operators.hpp"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace replay
{
namespace
{
std::string lower(std::string text)
{
    for (char& c : text)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

std::string trim(std::string const& text)
{
    auto const first = text.find_first_not_of(" \t");
    if (first == std::string::npos)
    {
        return {};
    }
    return text.substr(first, text.find_last_not_of(" \t") - first + 1);
}

bool hasDuplicate(std::vector<int> list)
{
    std::sort(list.begin(), list.end());
    return std::adjacent_find(list.begin(), list.end()) != list.end();
}

// Ok when `channels` is non-empty, owned by `op` and has no channel twice.
bool validControl(Operator const& op, std::vector<int> const& channels, std::string& error)
{
    if (channels.empty())
    {
        error = "channels must not be empty";
        return false;
    }
    for (int const channel : channels)
    {
        if (!op.owns(channel))
        {
            error = "operator " + std::to_string(op.index) + " does not own channel " + std::to_string(channel);
            return false;
        }
    }
    if (hasDuplicate(channels))
    {
        error = "a channel is listed twice";
        return false;
    }
    return true;
}
} // namespace

bool Operator::owns(int channel) const
{
    return std::find(channels.begin(), channels.end(), channel) != channels.end();
}

std::string Operators::channelList(std::vector<int> const& channels)
{
    std::string out;
    for (int const channel : channels)
    {
        out += (out.empty() ? "" : ",") + std::to_string(channel);
    }
    return out;
}

bool Operators::parseChannelList(std::string const& text, std::vector<int>& out)
{
    out.clear();
    auto const trimmed = trim(text);
    if (trimmed.empty())
    {
        return true;
    }
    // "1," or ",1": an empty element (getline drops the one after a trailing comma).
    if (trimmed.front() == ',' || trimmed.back() == ',')
    {
        return false;
    }
    std::stringstream stream(text);
    std::string item;
    while (std::getline(stream, item, ','))
    {
        item = trim(item);
        if (item.empty() || item.size() > 3 || !std::all_of(item.begin(), item.end(), [](unsigned char c) { return std::isdigit(c) != 0; }))
        {
            return false;
        }
        out.push_back(std::stoi(item));
    }
    return true;
}

bool Operators::parse(std::map<std::string, std::string> const& values, int channels, Operators& out, std::string& error)
{
    auto const take = [&](std::string const& key) -> std::string const* {
        auto const it = values.find(key);
        return it == values.end() ? nullptr : &it->second;
    };
    out.list_.clear();
    int count = 1;
    if (auto const* text = take("REPLAY_OPERATORS"))
    {
        auto const value = trim(*text);
        if (value.empty() || value.size() > 2 || !std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isdigit(c) != 0; }) ||
            std::stoi(value) < 1 || std::stoi(value) > kMax)
        {
            error = "REPLAY_OPERATORS is outside 1.." + std::to_string(kMax);
            return false;
        }
        count = std::stoi(value);
    }
    // OP<n>_LABEL, _CHANNELS or _MULTIVIEW of an operator that does not exist is a mistake, not a key to ignore
    // (OP<n>_CONTROLLED is state: one left by more operators before is dropped).
    for (auto const& [key, value] : values)
    {
        (void)value;
        if (key.size() < 4 || key.rfind("OP", 0) != 0 || std::isdigit(static_cast<unsigned char>(key[2])) == 0)
        {
            continue;
        }
        auto const underscore = key.find('_');
        if (underscore == std::string::npos || underscore > 5)
        {
            continue;
        }
        auto const digits = key.substr(2, underscore - 2);
        auto const field = key.substr(underscore + 1);
        if (!std::all_of(digits.begin(), digits.end(), [](unsigned char c) { return std::isdigit(c) != 0; }) ||
            (field != "LABEL" && field != "CHANNELS" && field != "MULTIVIEW"))
        {
            continue;
        }
        if (int const n = std::stoi(digits); n < 1 || n > count)
        {
            error = key + " is set but there is no operator " + std::to_string(n) + " (REPLAY_OPERATORS is " + std::to_string(count) + ", at most " +
                    std::to_string(kMax) + ")";
            return false;
        }
    }
    std::vector<int> owner(static_cast<std::size_t>(channels) + 1, 0);
    for (int n = 1; n <= count; ++n)
    {
        auto const prefix = "OP" + std::to_string(n) + "_";
        Operator op;
        op.index = n;
        auto const* label = take(prefix + "LABEL");
        op.label = label != nullptr && !label->empty() ? *label : "Operator " + std::to_string(n);
        auto const* list = take(prefix + "CHANNELS");
        if (list == nullptr)
        {
            // One operator owns every channel by default; with more, who owns what must be said.
            if (count > 1)
            {
                error = prefix + "CHANNELS must be set when REPLAY_OPERATORS is more than 1";
                return false;
            }
            for (int channel = 1; channel <= channels; ++channel)
            {
                op.channels.push_back(channel);
            }
        }
        else if (!parseChannelList(*list, op.channels))
        {
            error = prefix + "CHANNELS must be a comma list of channels, e.g. 1,2";
            return false;
        }
        if (op.channels.empty())
        {
            error = prefix + "CHANNELS is empty: an operator owns at least one channel";
            return false;
        }
        for (int const channel : op.channels)
        {
            if (channel < 1 || channel > channels)
            {
                error = prefix + "CHANNELS: channel " + std::to_string(channel) + " is outside 1.." + std::to_string(channels) + " (REPLAY_CHANNELS)";
                return false;
            }
            auto& by = owner[static_cast<std::size_t>(channel)];
            if (by != 0)
            {
                error = prefix + "CHANNELS: channel " + std::to_string(channel) + " is owned twice" +
                        (by == n ? "" : " (operator " + std::to_string(by) + " owns it)");
                return false;
            }
            by = n;
        }
        if (auto const* multiview = take(prefix + "MULTIVIEW"))
        {
            auto const v = lower(trim(*multiview));
            if (v == "true" || v == "1" || v == "yes" || v == "on")
            {
                op.multiview = true;
            }
            else if (v != "false" && v != "0" && v != "no" && v != "off")
            {
                error = prefix + "MULTIVIEW must be a boolean";
                return false;
            }
        }
        std::vector<int> controlled;
        std::string ignored;
        if (auto const* stored = take(controlledKey(n)); stored != nullptr && parseChannelList(*stored, controlled) && validControl(op, controlled, ignored))
        {
            op.controlled = controlled;
        }
        else
        {
            op.controlled = {op.channels.front()};
        }
        out.list_.push_back(std::move(op));
    }
    return true;
}

Operator const* Operators::find(int index) const
{
    for (auto const& op : list_)
    {
        if (op.index == index)
        {
            return &op;
        }
    }
    return nullptr;
}

int Operators::ownerOf(int channel) const
{
    for (auto const& op : list_)
    {
        if (op.owns(channel))
        {
            return op.index;
        }
    }
    return 0;
}

Operators::Control Operators::setControl(int index, std::vector<int> const& channels, std::string& error)
{
    error.clear();
    for (auto& op : list_)
    {
        if (op.index == index)
        {
            if (!validControl(op, channels, error))
            {
                return Control::Invalid;
            }
            op.controlled = channels;
            return Control::Ok;
        }
    }
    error = "unknown operator";
    return Control::UnknownOperator;
}

bool Operators::sameLayout(Operators const& other) const
{
    return std::equal(list_.begin(), list_.end(), other.list_.begin(), other.list_.end(),
        [](Operator const& a, Operator const& b) { return a.index == b.index && a.channels == b.channels && a.multiview == b.multiview; });
}

void Operators::setLabels(Operators const& other)
{
    for (auto& op : list_)
    {
        if (auto const* source = other.find(op.index))
        {
            op.label = source->label;
        }
    }
}
} // namespace replay
