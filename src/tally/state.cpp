#include "tally/state.hpp"

#include "tally/tsl.hpp"

namespace replay
{
char const* tallyLinkName(TallyLink link)
{
    switch (link)
    {
    case TallyLink::Pending:
        return "pending";
    case TallyLink::Ok:
        return "ok";
    case TallyLink::Lost:
        return "lost";
    case TallyLink::None:
        break;
    }
    return "none";
}

bool TallySlot::applyIs07(TallyKind kind, bool value, TallyLink link)
{
    auto& receiver = kind == TallyKind::Program ? program_ : preview_;
    switch (link)
    {
    case TallyLink::None:
        receiver = Receiver{};
        return false;
    case TallyLink::Pending:
    case TallyLink::Lost:
        // Unknown: off, and the next state is a new baseline.
        receiver.active = true;
        receiver.link = link;
        receiver.value = false;
        receiver.known = false;
        return false;
    case TallyLink::Ok:
        break;
    }
    bool const rising = kind == TallyKind::Program && receiver.active && receiver.known && receiver.link == TallyLink::Ok && !receiver.value && value;
    receiver.active = true;
    receiver.link = TallyLink::Ok;
    receiver.value = value;
    receiver.known = true;
    return rising;
}

bool TallySlot::applyTsl(int lh, int rh, int text)
{
    bool const wasRed = tslSeen_ && (tslLh_ == 1 || tslText_ == 1);
    tslSeen_ = true;
    tslLh_ = lh;
    tslRh_ = rh;
    tslText_ = text;
    bool const red = lh == 1 || text == 1;
    return !is07() && red && !wasRed;
}

bool TallySlot::is07() const
{
    return program_.active || preview_.active;
}

bool TallySlot::program() const
{
    if (is07())
    {
        return program_.link == TallyLink::Ok && program_.value;
    }
    int const tally = effectiveTally(tslLh_, tslRh_, tslText_);
    return tally == 1 || tally == 3;
}

bool TallySlot::preview() const
{
    if (is07())
    {
        return preview_.link == TallyLink::Ok && preview_.value;
    }
    int const tally = effectiveTally(tslLh_, tslRh_, tslText_);
    return tally == 2 || tally == 3;
}

std::string TallySlot::link() const
{
    if (is07())
    {
        // Pending shows as ok (off until the state comes): lost is only a failed connection or 12 s without a message.
        bool const lost = (program_.active && program_.link == TallyLink::Lost) || (preview_.active && preview_.link == TallyLink::Lost);
        return lost ? "lost" : "ok";
    }
    return tslSeen_ ? "ok" : "none";
}

std::string TallySlot::path() const
{
    if (is07())
    {
        return "is07";
    }
    return tslSeen_ ? "tsl" : "none";
}

int TallySlot::numeric() const
{
    if (is07())
    {
        return program() ? 1 : preview() ? 2 : 0;
    }
    return effectiveTally(tslLh_, tslRh_, tslText_);
}

std::string TallySlot::json() const
{
    return std::string("{\"program\":") + (program() ? "true" : "false") + ",\"preview\":" + (preview() ? "true" : "false") + ",\"link\":\"" + link() +
           "\",\"path\":\"" + path() + "\"}";
}
} // namespace replay
