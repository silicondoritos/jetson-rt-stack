"""Point-in-polygon and segment crossing on normalized image coordinates."""
from __future__ import annotations

Point = tuple[float, float]


def inside(p: Point, poly: list[Point]) -> bool:
    """Even-odd rule; points on an edge may land either way, which is fine for noisy boxes."""
    x, y = p
    n = len(poly)
    c = False
    j = n - 1
    for i in range(n):
        xi, yi = poly[i]
        xj, yj = poly[j]
        if (yi > y) != (yj > y) and x < (xj - xi) * (y - yi) / (yj - yi) + xi:
            c = not c
        j = i
    return c


def _orient(a: Point, b: Point, c: Point) -> float:
    return (b[0] - a[0]) * (c[1] - a[1]) - (b[1] - a[1]) * (c[0] - a[0])


def crossing(p0: Point, p1: Point, a: Point, b: Point) -> int:
    """+1 if the move p0 -> p1 crosses line a-b from its left to its right side, -1 the other way, 0 if not.

    "Left" is the side where orient(a, b, p) > 0. Touching counts as not crossing, so a track that
    jitters exactly on the line does not cross back and forth.
    """
    d0, d1 = _orient(a, b, p0), _orient(a, b, p1)
    if d0 == 0 or d1 == 0 or (d0 > 0) == (d1 > 0):
        return 0
    e0, e1 = _orient(p0, p1, a), _orient(p0, p1, b)
    if (e0 > 0) == (e1 > 0) or e0 == 0 or e1 == 0:
        return 0
    return 1 if d0 > 0 else -1


def anchor(box: list[float]) -> Point:
    """Ground contact point of a box: bottom centre. Zones are drawn on the ground, not in the air."""
    x0, _, x1, y1 = box
    return ((x0 + x1) / 2.0, y1)
