#ifndef SPARTAN3E_POLISH_H
#define SPARTAN3E_POLISH_H

#include <functional>

#include "nextpnr.h"

NEXTPNR_NAMESPACE_BEGIN

// The polish of the critical path on a routed design (pmnmalo/Silinx#2982), as Silinx's own router did it: polish.cc.
struct PolishCfg
{
    int changes = 300;            // the changes kept, at most
    int stale = 24;               // changes in a row that leave the period as it is
    int64_t max_visits = 20000000; // the wires its searches may visit in all
    delay_t steal = 5;            // the cost of a wire of another net (ps)
    int steal_nets = 8;           // the other nets a change may route again
    int lookahead = 16;           // the changes after one that makes the path longer, 0: none
    // a branch's load on a routed net's wire, and whether that is the driver's; whether a PIP off the wire is a branch
    std::function<delay_t(const NetInfo *, WireId, bool &)> load;
    std::function<bool(PipId, bool)> is_branch;
    std::function<bool(PipId)> pip_ok; // the architecture's own bar on a PIP
};

void polish_critical_path(Context *ctx, const PolishCfg &cfg);

NEXTPNR_NAMESPACE_END

#endif
