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
        int x0 = w, y0 = h, x1 = -1, y1 = -1;
        for (WireId tw : ctx->get_tile_wire_range(wire)) {
            int x, y;
            tile_xy(ctx->chip_info, tw.tile, x, y);
            at.emplace_back(x, y);
            x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
        }
        if (x0 == x1 && y0 == y1)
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
        for (auto [x, y] : at) {
            in[y * w + x] = 1;
            for (int b = x0; b < x1; b++)
                col[b * h + y] = 1;
            for (int b = y0; b < y1; b++)
                row[b * w + x] = 1;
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
    // is crossed, true; false when it is crossed or crossed nowhere
    auto grow = [](const uint8_t *over, int n, int &lo, int &hi) {
        for (int k = lo; k <= hi; k++)
            if (over[k])
                return false;
        int a = lo - 1, b = hi + 1;
        while (a >= 0 && !over[a])
            a--;
        while (b < n && !over[b])
            b++;
        if (a < 0 && b >= n)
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
                moved |= grow(&col[b * h], h, bb.y0, bb.y1);
        for (int b = bb.y0; b < bb.y1; b++)
            if (tiles(bb.x0, bb.y0, bb.x1, b) && tiles(bb.x0, b + 1, bb.x1, bb.y1))
                moved |= grow(&row[b * w], w, bb.x0, bb.x1);
    }
    return bb;
}

} // namespace s6

NEXTPNR_NAMESPACE_END
