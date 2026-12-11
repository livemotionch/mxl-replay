#pragma once

// The tally of one slot (a channel or a camera) over NMOS IS-07: the stack's tally, two boolean receivers per slot.
// The engine acts on what this reports, and the status shows the same (SPECIFICATION.md §8.8).

#include <string>

namespace replay
{
enum class TallyKind
{
    Program,
    Preview,
};

// The link of one IS-07 receiver. Pending: activated, its state not received yet (off; at most 12 s, then Lost).
enum class TallyLink
{
    None,
    Pending,
    Ok,
    Lost,
};

class TallySlot
{
public:
    // A report from an IS-07 receiver. True when it is a rising red seen on a live link: the program receiver
    // went from off to on between two states of one live connection. The first state after an activation or a
    // lost link is the baseline and never plays; a lost link never plays.
    bool applyIs07(TallyKind kind, bool value, TallyLink link);

    // An IS-07 receiver is activated (connected over IS-05): IS-07 is the slot's path.
    [[nodiscard]] bool is07() const;
    [[nodiscard]] bool program() const;
    [[nodiscard]] bool preview() const;
    // "ok", "lost" or "none".
    [[nodiscard]] std::string link() const;
    // "is07" or "none".
    [[nodiscard]] std::string path() const;
    // 0 off, 1 red, 2 green: Program 1, Preview only 2 (both: 1).
    [[nodiscard]] int numeric() const;
    // {"program":…,"preview":…,"link":…,"path":…}
    [[nodiscard]] std::string json() const;

private:
    struct Receiver
    {
        bool active = false;
        TallyLink link = TallyLink::None;
        bool value = false;
        bool known = false; // a state received on the current live link
    };
    Receiver program_;
    Receiver preview_;
};

[[nodiscard]] char const* tallyLinkName(TallyLink link);
} // namespace replay
