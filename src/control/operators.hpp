#pragma once

#include <map>
#include <string>
#include <vector>

namespace replay
{
// A control position (docs/plans/multiview.md §1): it owns channels and controls some of them now.
struct Operator
{
    int index = 1;
    std::string label;
    // The channels it owns (a channel has at most one owner; an unowned one is an automation channel).
    std::vector<int> channels;
    // The channels it controls now, in order; the first is the primary. Always a non-empty subset of `channels`.
    std::vector<int> controlled;
    // Its own multiview sender (OP<n>_MULTIVIEW).
    bool multiview = false;

    [[nodiscard]] int primary() const { return controlled.empty() ? 0 : controlled.front(); }
    [[nodiscard]] bool owns(int channel) const;
};

// The operators of one replay. Pure: no engine, no files. Control changes only through setControl.
class Operators
{
public:
    static constexpr int kMax = 8;

    enum class Control
    {
        Ok,
        UnknownOperator,
        Invalid, // empty, or a channel the operator does not own (or the same channel twice)
        Unsaved, // set, but the state directory could not be written (Engine::setControl)
    };

    // From the flat settings (REPLAY_OPERATORS, OP<n>_LABEL, OP<n>_CHANNELS, OP<n>_MULTIVIEW, OP<n>_CONTROLLED) and
    // REPLAY_CHANNELS. False with `error` naming the key. An invalid OP<n>_CONTROLLED is not an error: it is kept
    // in the state directory, so it falls back to the operator's first channel.
    static bool parse(std::map<std::string, std::string> const& values, int channels, Operators& out, std::string& error);

    [[nodiscard]] std::vector<Operator> const& list() const { return list_; }
    // Null when unknown.
    [[nodiscard]] Operator const* find(int index) const;
    // The operator owning `channel`; 0 when unowned.
    [[nodiscard]] int ownerOf(int channel) const;
    // Sets what operator `index` controls. `error` says why when not Ok.
    Control setControl(int index, std::vector<int> const& channels, std::string& error);
    // Same count, labels aside: the same owners and multiview senders (else the change needs a restart).
    [[nodiscard]] bool sameLayout(Operators const& other) const;
    // The labels of `other`'s operators with the same index (an import).
    void setLabels(Operators const& other);

    [[nodiscard]] static std::string controlledKey(int index) { return "OP" + std::to_string(index) + "_CONTROLLED"; }
    // "1,2"; parsed back by parseChannelList.
    [[nodiscard]] static std::string channelList(std::vector<int> const& channels);
    // A comma list of channel numbers (spaces allowed). False when it is not one.
    static bool parseChannelList(std::string const& text, std::vector<int>& out);

private:
    std::vector<Operator> list_;
};
} // namespace replay
