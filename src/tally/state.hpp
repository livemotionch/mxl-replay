#pragma once

// The tally of one slot (a channel or a camera), from either path: NMOS IS-07 (the stack's tally, two boolean
// receivers per slot) or TSL UMD 5.0 (a channel only, the replay without the stack). Source-neutral: the engine
// acts on what this reports, and the status shows the same (SPECIFICATION.md §8.8).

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
    // A TSL display for this slot. True on a rising red (LH or the text tally) while no IS-07 receiver is
    // activated; with one activated the TSL tally is kept but ignored.
    bool applyTsl(int lh, int rh, int text);

    // An IS-07 receiver is activated (connected over IS-05): IS-07 is the slot's path.
    [[nodiscard]] bool is07() const;
    [[nodiscard]] bool program() const;
    [[nodiscard]] bool preview() const;
    // "ok", "lost" or "none".
    [[nodiscard]] std::string link() const;
    // "is07", "tsl" or "none".
    [[nodiscard]] std::string path() const;
    // 0 off, 1 red, 2 green, 3 amber. IS-07: Program 1, Preview only 2 (both: 1). TSL: the display's tally.
    [[nodiscard]] int numeric() const;
    // {"program":…,"preview":…,"link":…,"path":…}
    [[nodiscard]] std::string json() const;

    [[nodiscard]] int tslLh() const { return tslLh_; }
    [[nodiscard]] int tslRh() const { return tslRh_; }
    [[nodiscard]] int tslText() const { return tslText_; }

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
    bool tslSeen_ = false;
    int tslLh_ = 0;
    int tslRh_ = 0;
    int tslText_ = 0;
};

[[nodiscard]] char const* tallyLinkName(TallyLink link);
} // namespace replay
