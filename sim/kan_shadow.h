#pragma once

#include <ostream>
#include "ev.h"
#include "sim_types.h"

namespace sim {

// Owned by sim_run only while logging. No policy action is returned.
struct KanShadow {
    std::ostream& out;
    long ankanOpp = 0, riichiAnkanOpp = 0, kakanOpp = 0;
    long daiminkanOpp = 0, daiminkanRonAvail = 0;
    long shadowOk = 0, shadowFail = 0, wouldAnkan = 0, shapeKept = 0, disagreeSimple = 0;
    double diffSum = 0, diffSqSum = 0, totalMs = 0, maxMs = 0;

    explicit KanShadow(std::ostream& stream) : out(stream) {}
    void draw(const View&, const sanma::EvContext&, const sanma::EvParams&);
    void discard(const View&, int discarder, PhysTile, bool declaration);
    void summary(std::ostream&) const;
};

} // namespace sim
