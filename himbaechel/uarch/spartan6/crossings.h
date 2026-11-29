/*
 *  nextpnr -- Next Generation Place and Route
 *
 *  Copyright (C) 2026  Pedro Maló
 *
 *  Permission to use, copy, modify, and/or distribute this software for any
 *  purpose with or without fee is hereby granted, provided that the above
 *  copyright notice and this permission notice appear in all copies.
 *
 *  THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 *  WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 *  MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 *  ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 *  WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 *  ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 *  OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 *
 */

// Spartan-6: where the general interconnect crosses between two columns (and two rows), for router 2's bounding boxes
// (pmnmalo/Silinx#6061). The XC6SLX45's die has a hole, the area of the LX45T's GTPs and PCIe block: in its rows 0 to
// 35 no general wire crosses its columns 25 to 34, only the clock rows' HCLK wires do. An arc from one side to the other
// whose box stays in those rows has one way across, a global clock line through a BUFH's route-through, and two such
// arcs fight for it: router 2 explored 140 000 wires an arc, 40 iterations, for 60 to 100 s, before the box was left. Its
// box goes round the hole instead, to the nearest rows a general wire crosses.

#ifndef SPARTAN6_CROSSINGS_H
#define SPARTAN6_CROSSINGS_H

#include <cstdint>
#include <vector>

#include "nextpnr.h"

NEXTPNR_NAMESPACE_BEGIN

namespace s6 {

struct Crossings
{
    int w = 0, h = 0, margin_x = 3, margin_y = 3;   // the grid; router 2's margins (bbMargin)
    std::vector<uint8_t> col;   // col[b * h + y]: a general wire crosses between columns b and b + 1 in row y
    std::vector<uint8_t> row;   // row[b * w + x]: between rows b and b + 1 in column x
    std::vector<int> sum;       // the tiles a general wire is in, summed: sum[(y + 1) * (w + 1) + x + 1] over [0, x] x [0, y]
    // general: a PIP's flag of the general interconnect (gen/s6_gen.py's FLAG_GENERAL)
    void init(Context *ctx, uint32_t general);
    // bb (an arc's tiles) widened where a column (a row) between its sides, each with general wires in it, has none
    // crossing it inside bb nor within router 2's margin of it: to the nearest rows (columns) where one does
    BoundingBox widen(BoundingBox bb) const;

  private:
    int tiles(int x0, int y0, int x1, int y1) const;
};

} // namespace s6

NEXTPNR_NAMESPACE_END

#endif
