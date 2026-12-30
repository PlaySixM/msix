#pragma once
// Perspective mapping between a view's rectangle and a quadrilateral on the surface (C012: a UI view
// shown on an object in the world, such as the screen of the character's phone). Header-only, no
// dependencies, so the game, the bridge and tests share one definition.
//
// Corners are in surface pixels, in the order top-left, top-right, bottom-left, bottom-right of the view
// (the order of a triangle strip over the unit square).
#include <array>
#include <cmath>
#include <optional>

namespace msix::rt::ui {

struct Quad {
    std::array<float, 4> x{}, y{}; ///< TL, TR, BL, BR
};

/// A 3x3 homography (row-major) taking unit-square coordinates (u, v) to surface pixels.
struct Homography {
    std::array<double, 9> m{};
    [[nodiscard]] bool apply(double u, double v, double& px, double& py) const noexcept {
        const double w = m[6] * u + m[7] * v + m[8];
        if (std::fabs(w) < 1e-12)
            return false;
        px = (m[0] * u + m[1] * v + m[2]) / w;
        py = (m[3] * u + m[4] * v + m[5]) / w;
        return true;
    }
};

/// The homography taking the unit square (0,0) (1,0) (0,1) (1,1) to the quad's corners; nullopt when the
/// quad is degenerate (three corners on a line). Heckbert's square-to-quadrilateral construction.
[[nodiscard]] inline std::optional<Homography> unit_to_quad(const Quad& q) noexcept {
    // Square corners (0,0)->TL, (1,0)->TR, (1,1)->BR, (0,1)->BL.
    const double x0 = q.x[0], y0 = q.y[0], x1 = q.x[1], y1 = q.y[1], x2 = q.x[3], y2 = q.y[3], x3 = q.x[2], y3 = q.y[2];
    const double sx = x0 - x1 + x2 - x3, sy = y0 - y1 + y2 - y3;
    Homography h;
    if (std::fabs(sx) < 1e-9 && std::fabs(sy) < 1e-9) { // affine
        h.m = {x1 - x0, x3 - x0, x0, y1 - y0, y3 - y0, y0, 0, 0, 1};
    } else {
        const double dx1 = x1 - x2, dx2 = x3 - x2, dy1 = y1 - y2, dy2 = y3 - y2;
        const double den = dx1 * dy2 - dx2 * dy1;
        if (std::fabs(den) < 1e-12)
            return std::nullopt;
        const double g = (sx * dy2 - dx2 * sy) / den, k = (dx1 * sy - sx * dy1) / den;
        h.m = {x1 - x0 + g * x1, x3 - x0 + k * x3, x0, y1 - y0 + g * y1, y3 - y0 + k * y3, y0, g, k, 1};
    }
    // Degenerate if the matrix is singular (the corners on a line) or the corners do not come back.
    const auto& a = h.m;
    const double det = a[0] * (a[4] * a[8] - a[5] * a[7]) - a[1] * (a[3] * a[8] - a[5] * a[6]) + a[2] * (a[3] * a[7] - a[4] * a[6]);
    if (std::fabs(det) < 1e-6)
        return std::nullopt;
    double px = 0, py = 0;
    if (!h.apply(1, 1, px, py) || std::fabs(px - q.x[3]) > 0.5 || std::fabs(py - q.y[3]) > 0.5)
        return std::nullopt;
    return h;
}

/// The inverse: a surface point to unit-square coordinates. Returns nullopt when the point is outside the
/// quad (or the quad is degenerate).
[[nodiscard]] inline std::optional<std::array<double, 2>> quad_to_unit(const Quad& q, double px, double py) noexcept {
    auto h = unit_to_quad(q);
    if (!h)
        return std::nullopt;
    const auto& a = h->m;
    // Adjugate of the 3x3 matrix (the inverse up to scale).
    const double i0 = a[4] * a[8] - a[5] * a[7], i1 = a[2] * a[7] - a[1] * a[8], i2 = a[1] * a[5] - a[2] * a[4];
    const double i3 = a[5] * a[6] - a[3] * a[8], i4 = a[0] * a[8] - a[2] * a[6], i5 = a[2] * a[3] - a[0] * a[5];
    const double i6 = a[3] * a[7] - a[4] * a[6], i7 = a[1] * a[6] - a[0] * a[7], i8 = a[0] * a[4] - a[1] * a[3];
    const double w = i6 * px + i7 * py + i8;
    if (std::fabs(w) < 1e-12)
        return std::nullopt;
    const double u = (i0 * px + i1 * py + i2) / w, v = (i3 * px + i4 * py + i5) / w;
    if (u < 0 || u > 1 || v < 0 || v > 1)
        return std::nullopt;
    return std::array<double, 2>{u, v};
}

/// Projective weights for drawing the quad as two triangles with perspective-correct texture coordinates:
/// each vertex carries (u*q, v*q, q), and the pixel shader divides by the interpolated q. From the
/// intersection of the diagonals TL-BR and TR-BL; nullopt for a non-convex or degenerate quad.
[[nodiscard]] inline std::optional<std::array<float, 4>> projective_weights(const Quad& q) noexcept {
    // Diagonals: TL(0)->BR(3) and TR(1)->BL(2).
    const double ax = q.x[0], ay = q.y[0], bx = q.x[3], by = q.y[3], cx = q.x[1], cy = q.y[1], dx = q.x[2], dy = q.y[2];
    const double r1x = bx - ax, r1y = by - ay, r2x = dx - cx, r2y = dy - cy;
    const double den = r1x * r2y - r1y * r2x;
    if (std::fabs(den) < 1e-12)
        return std::nullopt;
    const double t = ((cx - ax) * r2y - (cy - ay) * r2x) / den;
    const double s = ((cx - ax) * r1y - (cy - ay) * r1x) / den;
    if (t <= 0 || t >= 1 || s <= 0 || s >= 1)
        return std::nullopt; // not convex
    const double ix = ax + t * r1x, iy = ay + t * r1y;
    auto dist = [&](double x, double y) { return std::hypot(x - ix, y - iy); };
    const double d0 = dist(ax, ay), d3 = dist(bx, by), d1 = dist(cx, cy), d2 = dist(dx, dy);
    if (d0 <= 0 || d1 <= 0 || d2 <= 0 || d3 <= 0)
        return std::nullopt;
    return std::array<float, 4>{static_cast<float>((d0 + d3) / d3), static_cast<float>((d1 + d2) / d2),
                                static_cast<float>((d2 + d1) / d1), static_cast<float>((d3 + d0) / d0)};
}

/// The quad covered by a sub-rectangle of a view whose whole rectangle is shown on `whole` (e.g. a phone
/// app over part of the phone shell). (u0, v0)-(u1, v1) in the view's unit coordinates.
[[nodiscard]] inline std::optional<Quad> sub_quad(const Quad& whole, double u0, double v0, double u1, double v1) noexcept {
    auto h = unit_to_quad(whole);
    if (!h)
        return std::nullopt;
    Quad out;
    const double us[4] = {u0, u1, u0, u1}, vs[4] = {v0, v0, v1, v1};
    for (int i = 0; i < 4; ++i) {
        double px = 0, py = 0;
        if (!h->apply(us[i], vs[i], px, py))
            return std::nullopt;
        out.x[static_cast<std::size_t>(i)] = static_cast<float>(px);
        out.y[static_cast<std::size_t>(i)] = static_cast<float>(py);
    }
    return out;
}

} // namespace msix::rt::ui
