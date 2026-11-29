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

#include "crossings.h"

#include <algorithm>

NEXTPNR_NAMESPACE_BEGIN

namespace s6 {

void Crossings::init(Context *ctx, uint32_t general)
{
    // (router 2's margins, its defaults unless set)
    auto margin = [&](const char *name) { return ctx->settings.count(ctx->id(name)) ? ctx->setting<int>(name) : 3; };
    margin_x = margin("router2/bbMargin/x");
    margin_y = margin("router2/bbMargin/y");
    w = ctx->getGridDimX();
    h = ctx->getGridDimY();
    col.assign(w * h, 0);
    row.assign(w * h, 0);
    std::vector<uint8_t> in(w * h, 0);
    std::vector<std::pair<int, int>> at;
    for (WireId wire : ctx->getWires()) {
        if (!is_nodal_wire(ctx->chip_info, wire.tile, wire.index))
            continue;
        // the node's tiles, if it spans more than one
        at.clear();
        for (WireId tw : ctx->get_tile_wire_range(wire)) {
            int x, y;
            tile_xy(ctx->chip_info, tw.tile, x, y);
            at.emplace_back(x, y);
        }
        if (std::all_of(at.begin(), at.end(), [&](auto p) { return p == at.front(); }))
            continue;
        // (of the general interconnect: a PIP of it drives the node)
        bool gen = false;
        for (PipId p : ctx->getPipsUphill(wire))
            if (chip_pip_info(ctx->chip_info, p).flags & general) {
                gen = true;
                break;
            }
        if (!gen)
            continue;
        // it crosses between two columns in a row where it has tiles on both sides, between two rows in a column
        // where it has (a node of a hole's edge joins stubs in other rows: the XC6SLX45's ER1B3 at row 36 has wires
        // at X27 in rows 1, 9 and 26)
        std::sort(at.begin(), at.end(), [](auto a, auto b) { return std::make_pair(a.second, a.first) < std::make_pair(b.second, b.first); });
        for (size_t i = 0, j; i < at.size(); i = j) {
            for (j = i; j < at.size() && at[j].second == at[i].second; j++)
                in[at[j].second * w + at[j].first] = 1;
            for (int b = at[i].first; b < at[j - 1].first; b++)
                col[b * h + at[i].second] = 1;
        }
        std::sort(at.begin(), at.end());
        for (size_t i = 0, j; i < at.size(); i = j) {
            for (j = i; j < at.size() && at[j].first == at[i].first; j++)
                ;
            for (int b = at[i].second; b < at[j - 1].second; b++)
                row[b * w + at[i].first] = 1;
        }
    }
    sum.assign((w + 1) * (h + 1), 0);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            sum[(y + 1) * (w + 1) + x + 1] =
                    in[y * w + x] + sum[y * (w + 1) + x + 1] + sum[(y + 1) * (w + 1) + x] - sum[y * (w + 1) + x];
}

int Crossings::tiles(int x0, int y0, int x1, int y1) const
{
    return sum[(y1 + 1) * (w + 1) + x1 + 1] - sum[y0 * (w + 1) + x1 + 1] - sum[(y1 + 1) * (w + 1) + x0] +
           sum[y0 * (w + 1) + x0];
}

BoundingBox Crossings::widen(BoundingBox bb) const
{
    if (sum.empty())
        return bb;
    bb.x0 = std::max(bb.x0, 0), bb.y0 = std::max(bb.y0, 0), bb.x1 = std::min(bb.x1, w - 1), bb.y1 = std::min(bb.y1, h - 1);
    // a boundary crossed nowhere inside [lo, hi] (its sides with general wires): [lo, hi] grown to the nearest place it
    // is crossed, true; false when it is crossed, crossed nowhere or crossed within router 2's margin
    auto grow = [](const uint8_t *over, int n, int margin, int &lo, int &hi) {
        for (int k = lo; k <= hi; k++)
            if (over[k])
                return false;
        int a = lo - 1, b = hi + 1;
        while (a >= 0 && !over[a])
            a--;
        while (b < n && !over[b])
            b++;
        // (crossed nowhere, or within router 2's margin: a box in one CLB column, whose switch boxes are the next one's)
        if ((a < 0 && b >= n) || (a >= 0 && lo - a <= margin) || (b < n && b - hi <= margin))
            return false;
        if (b >= n || (a >= 0 && lo - a <= b - hi))
            lo = a;
        else
            hi = b;
        return true;
    };
    for (bool moved = true; moved;) {
        moved = false;
        for (int b = bb.x0; b < bb.x1; b++)
            if (tiles(bb.x0, bb.y0, b, bb.y1) && tiles(b + 1, bb.y0, bb.x1, bb.y1))
                moved |= grow(&col[b * h], h, margin_y, bb.y0, bb.y1);
        for (int b = bb.y0; b < bb.y1; b++)
            if (tiles(bb.x0, bb.y0, bb.x1, b) && tiles(bb.x0, b + 1, bb.x1, bb.y1))
                moved |= grow(&row[b * w], w, margin_x, bb.x0, bb.x1);
    }
    return bb;
}

} // namespace s6

NEXTPNR_NAMESPACE_END
