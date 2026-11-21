// head_pose.h: headphone motion (CoreMotion's attitude) to the spatial mixer's head angles, and the
// anchor that keeps the sound at the screen.
#include <cmath>
#include <cstdio>
#include <initializer_list>
#include "head_pose.h"

namespace {
int failures = 0, checks = 0;
void check(bool good, const char *label)
{
    ++checks;
    if (!good) { ++failures; std::printf("HEAD POSE FAIL: %s\n", label); }
}

constexpr double to_rad = M_PI / 180.0;
head_quat about(double ax, double ay, double az, double degrees)
{
    const double h = degrees * to_rad * 0.5, s = std::sin(h);
    return {std::cos(h), ax * s, ay * s, az * s};
}

// CoreMotion's attitude for Euler angles (yaw + left, pitch + up, roll + right ear down):
// R = Rz(yaw) Rx(pitch) Ry(roll).
head_quat cm_attitude(double yaw, double pitch, double roll)
{
    return about(0, 0, 1, yaw) * about(1, 0, 0, pitch) * about(0, 1, 0, roll);
}

head_quat negated(const head_quat &q) { return {-q.w, -q.x, -q.y, -q.z}; }

// Angles equal as directions: yaw and roll wrap at 180.
bool same_angle(double a, double b, double within = 1e-3)
{
    double d = std::fmod(a - b, 360.0);
    if (d > 180.0) d -= 360.0;
    if (d < -180.0) d += 360.0;
    return std::fabs(d) < within;
}

bool is(const head_angles &a, double yaw, double pitch, double roll, double within = 1e-3)
{
    return same_angle(a.yaw, yaw, within) && std::fabs(a.pitch - pitch) < within && same_angle(a.roll, roll, within);
}

using take = head_anchor::take;
}

int main()
{
    check(is(mixer_head_angles({}), 0, 0, 0), "a head at rest faces the front, level");
    // One axis at a time: the mixer turns right where CoreMotion turns left; up and the right ear's
    // drop agree.
    check(is(mixer_head_angles(cm_attitude(30, 0, 0)), -30, 0, 0), "turning left 30 is the mixer's yaw -30");
    check(is(mixer_head_angles(cm_attitude(-45, 0, 0)), 45, 0, 0), "turning right 45 is the mixer's yaw +45");
    check(is(mixer_head_angles(cm_attitude(0, 20, 0)), 0, 20, 0), "looking up 20 is the mixer's pitch +20");
    check(is(mixer_head_angles(cm_attitude(0, 0, 15)), 0, 0, 15), "the right ear down 15 is the mixer's roll +15");
    check(is(mixer_head_angles(cm_attitude(179, 0, 0)), -179, 0, 0) &&
              is(mixer_head_angles(cm_attitude(-179, 0, 0)), 179, 0, 0),
          "yaw wraps at the back");
    // Both turn yaw, then pitch, then roll, so every pose maps angle for angle; and a quaternion's
    // negation (CoreMotion may hand either) is the same pose.
    {
        bool all = true, signs = true;
        unsigned seed = 12345;
        auto next = [&](double lo, double hi) {
            seed = seed * 1664525u + 1013904223u;
            return lo + (hi - lo) * double(seed >> 8) / 16777216.0;
        };
        for (int i = 0; i < 200; i++) {
            const double yaw = next(-179, 179), pitch = next(-85, 85), roll = next(-179, 179);
            const head_angles a = mixer_head_angles(cm_attitude(yaw, pitch, roll));
            if (!is(a, -yaw, pitch, roll, 1e-2)) {
                all = false;
                std::printf("  pose %.2f %.2f %.2f gave %.3f %.3f %.3f\n", yaw, pitch, roll, a.yaw, a.pitch, a.roll);
            }
            signs &= is(mixer_head_angles(negated(cm_attitude(yaw, pitch, roll))), -yaw, pitch, roll, 1e-2);
        }
        check(all, "every pose maps to the mixer's (-yaw, pitch, roll)");
        check(signs, "a negated quaternion is the same pose");
    }
    {
        const head_angles a = mixer_head_angles({std::nan(""), 0, 0, 0});
        check(std::isfinite(a.yaw) && std::isfinite(a.pitch) && std::isfinite(a.roll), "a broken sample gives a level head, not NaN");
    }
    // The anchor the headphones' connection takes is a heading: the room stays level, whatever the
    // head's tilt as the buds go in.
    {
        head_anchor anchor;
        check(is(anchor.update(cm_attitude(40, 0, 0), 0.0), 0, 0, 0), "the first sample's heading is the front");
        check(is(anchor.update(cm_attitude(70, 0, 0), 0.02), -30, 0, 0), "a turn left of the anchor is yaw -30");
        head_anchor tilted;
        check(is(tilted.update(cm_attitude(10, -30, 20), 0.0), 0, -30, 20),
              "buds put in looking down, head tilted: the room stays level");
        head_anchor straight_down;
        check(is(straight_down.update(cm_attitude(25, -89.9, 0), 0.0), 0, -89.9, 0, 1e-2),
              "a heading even looking straight down");
    }
    // Recentring facing the screen takes the whole pose: a screen below the eyes is straight ahead.
    {
        head_anchor laptop;
        laptop.update({}, 0.0);
        laptop.recenter(take::pose);
        check(is(laptop.update(cm_attitude(0, -15, 3), 0.02), 0, 0, 0), "recentring takes the screen's tilt (and the buds' fit)");
        head_anchor level;
        level.recenter(take::pose);
        level.update(cm_attitude(0, -15, 0), 0.0);
        check(is(level.update(cm_attitude(0, 5, 0), 0.02), 0, 20, 0), "looking up from the screen is pitch from it");
        // The head turning about its own up axis from a tilted anchor is pure yaw: the anchor is
        // undone on the head's side (conj(reference) * q, not q * conj(reference)).
        head_anchor own;
        own.recenter(take::pose);
        const head_quat screen = cm_attitude(0, -15, 0);
        own.update(screen, 0.0);
        check(is(own.update(screen * about(0, 0, 1, 30), 0.02), -30, 0, 0), "a turn about the head's own up axis is yaw");
        head_anchor both;
        both.recenter(take::heading);
        both.recenter(take::pose);
        both.recenter(take::heading);
        check(is(both.update(cm_attitude(5, -15, 0), 0.0), 0, 0, 0), "a recentre outranks a connection asked in the same moment");
    }
    // A head held one way for a few seconds brings the front round to it (drift, a new posture, a
    // turned chair), near or far; a glance away does not; and pitch and roll are never followed.
    {
        head_anchor anchor;
        anchor.update({}, 0.0);
        head_angles a{};
        double t = 0.0;
        for (int i = 1; i <= 50 * 6; i++) a = anchor.update(cm_attitude(10, 0, 0), t = i * 0.02);
        check(std::fabs(a.yaw) < 9.0 && std::fabs(a.yaw) > 5.0, "held 10 off for 6 s, the front is on its way there");
        for (int i = 50 * 6 + 1; i <= 50 * 30; i++) a = anchor.update(cm_attitude(10, 0, 0), t = i * 0.02);
        check(std::fabs(a.yaw) < 0.01, "held for long, the front is there");
        head_anchor brief;
        brief.update({}, 0.0);
        for (int i = 1; i <= 50 * 4; i++) a = brief.update(cm_attitude(10, 0, 0), i * 0.02);
        check(is(a, -10, 0, 0, 0.01), "four seconds held is not yet followed");
        head_anchor laptop;
        laptop.update({}, 0.0);
        for (int i = 1; i <= 50 * 30; i++) a = laptop.update(negated(cm_attitude(10, -15, 4)), i * 0.02);
        check(std::fabs(a.yaw) < 1.0 && std::fabs(a.pitch + 15.0) < 0.05 && std::fabs(a.roll - 4.0) < 0.05,
              "looking down at a screen 10 off: the heading follows, the tilt stays (either sign of quaternion)");
        // A recentred anchor looking down at the screen: its heading turns about the room's up axis,
        // so its tilt stays the screen's (turning it about its own tilted up axis would roll it).
        head_anchor screen;
        screen.recenter(take::pose);
        screen.update(cm_attitude(0, -15, 0), 0.0);
        for (int i = 1; i <= 50 * 60; i++) a = screen.update(cm_attitude(10, -15, 0), i * 0.02);
        check(std::fabs(a.yaw) < 0.1 && std::fabs(a.pitch) < 0.05 && std::fabs(a.roll) < 0.05,
              "a tilted anchor's heading follows about the room's up axis");
        head_anchor glance;
        glance.update({}, 0.0);
        for (int i = 1; i <= 50 * 4; i++) a = glance.update(cm_attitude(40, 0, 0), t = i * 0.02);
        check(is(a, -40, 0, 0), "a glance 40 away leaves the front at the screen");
        for (int i = 50 * 4 + 1; i <= 50 * 5; i++) a = glance.update({}, t = i * 0.02);
        check(is(a, 0, 0, 0), "and looking back finds it there");
        head_anchor turned;
        turned.update({}, 0.0);
        for (int i = 1; i <= 50 * 30; i++) a = turned.update(cm_attitude(-120, 0, 0), t = i * 0.02);
        check(std::fabs(a.yaw) < 0.01, "a chair turned 120 and held: the front follows round");
        turned.recenter(take::heading);
        check(is(turned.update(cm_attitude(40, 0, 0), t + 0.02), 0, 0, 0), "a new heading anchor is the head's heading");
    }
    // The pull's heading difference wraps at the back, and a still head is still whichever sign
    // its quaternions come in.
    {
        head_anchor back;
        back.recenter(take::pose);
        back.update(cm_attitude(178, 0, 0), 0.0);
        head_angles a{};
        for (int i = 1; i <= 50 * 6; i++) a = back.update(cm_attitude(-178, 0, 0), i * 0.02);
        check(std::fabs(a.yaw) < 4.0, "a heading 4 off across the back is followed the short way");
        head_anchor flips;
        flips.update({}, 0.0);
        for (int i = 1; i <= 50 * 30; i++) {
            const head_quat q = cm_attitude(10, 0, 0);
            a = flips.update(i % 2 ? negated(q) : q, i * 0.02);
        }
        check(std::fabs(a.yaw) < 1.0, "samples alternating a quaternion and its negation are a still head");
        // Looking straight down, a heading anchor takes the crown's way (where the listener's body
        // faces), not the nose's, which says almost nothing there.
        head_anchor down;
        down.update(cm_attitude(25, -89.9, 30), 0.0);
        check(is(down.update(cm_attitude(-5, 0, 0), 0.02), 0, 0, 0, 0.05), "looking straight down, the crown gives the heading");
    }
    // The stream moving to the other bud carries the anchor across, whatever the new bud's frame and
    // wherever the listener looks then: the front, and a recentred tilt, stay.
    {
        bool kept = true;
        head_anchor one_bud; // the same head, no handover
        one_bud.recenter(take::pose);
        one_bud.update(cm_attitude(0, -15, 0), 0.0);
        const head_angles want = one_bud.update(cm_attitude(40, -15, 0), 0.02);
        for (const double jump : {0.0, 25.0, -60.0}) {
            head_anchor anchor;
            anchor.recenter(take::pose);
            anchor.update(cm_attitude(0, -15, 0), 0.0); // recentred on a laptop screen
            anchor.update(cm_attitude(40, -15, 0), 0.02); // looking away
            const head_quat away_new_bud = about(0, 0, 1, jump) * cm_attitude(40, -15, 0);
            anchor.carry(away_new_bud);
            const head_angles a = anchor.update(away_new_bud, 0.04);
            const head_angles back = anchor.update(about(0, 0, 1, jump) * cm_attitude(0, -15, 0), 0.06);
            if (!is(a, want.yaw, want.pitch, want.roll, 0.01) || !is(back, 0, 0, 0, 0.01)) {
                std::printf("  jump %.0f: away %.2f %.2f %.2f, back %.2f %.2f %.2f\n", jump, a.yaw, a.pitch, a.roll, back.yaw,
                            back.pitch, back.roll);
                kept = false;
            }
        }
        check(kept, "a bud handover keeps the front and the tilt");
        // Nor is the handover's heading jump a turn: a head held across it keeps bringing the front
        // round as one with no handover does.
        head_anchor still, twin;
        still.update({}, 0.0);
        twin.update({}, 0.0);
        head_angles a{}, b{};
        int i = 1;
        for (; i <= 300; i++) a = still.update(cm_attitude(10, 0, 0), i * 0.02), b = twin.update(cm_attitude(10, 0, 0), i * 0.02);
        still.carry(about(0, 0, 1, 25) * cm_attitude(10, 0, 0));
        for (; i <= 350; i++) {
            a = still.update(about(0, 0, 1, 25) * cm_attitude(10, 0, 0), i * 0.02);
            b = twin.update(cm_attitude(10, 0, 0), i * 0.02);
        }
        check(is(a, b.yaw, b.pitch, b.roll, 0.01) && std::fabs(b.yaw + 10.0) > 0.1, "a head held across a handover stays held");
    }
    // A head looking around never holds, even near the front.
    {
        head_anchor anchor;
        anchor.update({}, 0.0);
        for (int i = 1; i <= 50 * 30; i++) {
            const double t = i * 0.02;
            anchor.update(cm_attitude(15.0 * std::sin(2.0 * M_PI * 0.5 * t), 0, 0), t);
        }
        check(is(anchor.update({}, 30.02), 0, 0, 0, 0.05), "looking around leaves the anchor where it was");
    }
    // Samples far apart, or back in time, restart the hold.
    {
        head_anchor gappy;
        gappy.update({}, 0.0);
        head_angles a{};
        for (int i = 1; i <= 30; i++) a = gappy.update(cm_attitude(10, 0, 0), i * 1.0);
        check(is(a, -10, 0, 0), "samples a second apart are no hold");
        head_anchor back;
        back.update({}, 100.0);
        double t = 100.0;
        for (int i = 0; i < 240; i++) a = back.update(cm_attitude(10, 0, 0), t += 0.02);
        t -= 0.3; // the clock jumps back
        for (int i = 0; i < 50; i++) a = back.update(cm_attitude(10, 0, 0), t += 0.02);
        check(is(a, -10, 0, 0, 0.01), "a clock running backwards restarts the hold");
    }
    // A broken sample changes nothing: not the angles, not the anchor.
    {
        head_anchor anchor;
        anchor.update(cm_attitude(0, 0, 0), 0.0);
        const head_angles before = anchor.update(cm_attitude(20, 0, 0), 0.02);
        const head_angles a = anchor.update({std::nan(""), 0, 0, 0}, 0.04), b = anchor.update({0, 0, 0, 0}, 0.06);
        check(is(a, before.yaw, before.pitch, before.roll) && is(b, before.yaw, before.pitch, before.roll),
              "a broken sample repeats the last angles");
        head_anchor fresh;
        fresh.update({std::nan(""), 0, 0, 0}, 0.0);
        check(is(fresh.update(cm_attitude(40, 0, 0), 0.02), 0, 0, 0), "a broken sample is never the anchor");
    }
    std::printf("Head pose: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
