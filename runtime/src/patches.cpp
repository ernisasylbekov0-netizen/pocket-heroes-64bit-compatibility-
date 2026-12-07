// Game-specific patches applied after loading libgame.so. Keep this list short
// and documented: each entry changes behaviour only where the port requires it.
#include "rt.h"
#include "logsink.h"
#include <cstdlib>
#include <string>
#include <algorithm>

namespace rt {
bool g_aspect_fit = true;
void apply_game_patches(Module& m) {
    // 1) AndroidUtil::verifySignature(): compares the MD5 of the APK signing
    //    certificate with DroidHang's and calls CCDirector::end() on mismatch.
    //    Any rebuilt (and therefore re-signed) APK fails it, so it becomes a no-op.
    //    No purchase or licence logic is touched.
    if (u32 f = m.sym("_ZN11AndroidUtil15verifySignatureEv"))
        override_guest(f, "patch:verifySignature", [](Cpu&, Args&) { log("verifySignature skipped (re-signed port)"); });
    else log("warning: verifySignature not found");

    // 2) Aspect-correct layout. The game lays out a fixed 960x576 logical canvas
    //    and scales X and Y separately (UIResolution::lazyInit), which stretches
    //    everything on screens wider than 5:3. In "fit" mode the logical canvas is
    //    widened (or heightened) to the screen's shape so one uniform scale is used.
    std::string am = setting("aspect", "balanced");
    if (am != "fill" && am != "fit" && am != "stretch") am = "balanced";
    g_aspect_fit = am == "fit";
    u32 gsx = m.sym("_ZN12UIResolution9getScaleXEv"), gsy = m.sym("_ZN12UIResolution9getScaleYEv");
    if ((am == "fill" || am == "balanced") && gsx && gsy) {
        // backgrounds are sized with getScaleX()/getScaleY(): give both the larger
        // factor so they cover the screen uniformly (slight crop, no distortion).
        // Characters/UI keep the original uniform getScale() and positions.
        u32 lazy0 = m.sym("_ZN12UIResolution8lazyInitEv");
        u32 v_sx0 = m.sym("_ZN12UIResolution7_scaleXE"), v_sy0 = m.sym("_ZN12UIResolution7_scaleYE");
        // balanced: background stretch capped at 12% (rest is a small crop)
        const float max_stretch = am == "fill" ? 1.0f : 1.12f;
        auto bg_scale = [=](Cpu& c, bool want_x) {
            c.call(lazy0, {});
            float sx, sy; memcpy(&sx, mem.h(v_sx0), 4); memcpy(&sy, mem.h(v_sy0), 4);
            float big = sx > sy ? sx : sy, small = sx > sy ? sy : sx;
            float lo = std::max(small, big / max_stretch);  // smaller axis is raised toward the bigger one
            bool x_is_big = sx >= sy;
            return (want_x == x_is_big) ? big : lo;
        };
        override_guest(gsx, "patch:UIResolution::getScaleX", [=](Cpu& c, Args& a) { a.retf(bg_scale(c, true)); }, true);
        override_guest(gsy, "patch:UIResolution::getScaleY", [=](Cpu& c, Args& a) { a.retf(bg_scale(c, false)); }, true);
        log("aspect mode: %s (backgrounds: max stretch %.0f%%, remainder cropped)", am.c_str(), (max_stretch - 1) * 100);
    }
    u32 lazy = m.sym("_ZN12UIResolution8lazyInitEv");
    u32 v_scale = m.sym("_ZN12UIResolution6_scaleE"), v_sx = m.sym("_ZN12UIResolution7_scaleXE"),
        v_sy = m.sym("_ZN12UIResolution7_scaleYE"), v_log = m.sym("_ZN12UIResolution8_logicalE"),
        v_phy = m.sym("_ZN12UIResolution9_physicalE");
    u32 shared = m.sym("_ZN7cocos2d10CCDirector14sharedDirectorEv"), winsize = m.sym("_ZN7cocos2d10CCDirector10getWinSizeEv");
    if (g_aspect_fit && lazy && v_scale && v_sx && v_sy && v_log && v_phy && shared && winsize) {
        override_guest(lazy, "patch:UIResolution::lazyInit", [=](Cpu& c, Args&) {
            static bool done = false;
            if (done) return;
            u32 tmp = mem.malloc(8);
            u32 dir = u32(c.call(shared, {}));
            c.call(winsize, {tmp, dir});
            float W, H; memcpy(&W, mem.h(tmp), 4); memcpy(&H, mem.h(tmp + 4), 4); mem.free(tmp);
            if (W <= 0 || H <= 0) return;  // director not ready yet: try again next call
            float lw = 960.f, lh = 576.f;
            if (W / H > lw / lh) lw = lh * W / H; else lh = lw * H / W;
            float sc = W / lw;
            auto wf = [](u32 a, float v) { memcpy(mem.h(a), &v, 4); };
            wf(v_log, lw); wf(v_log + 4, lh); wf(v_phy, W); wf(v_phy + 4, H);
            wf(v_sx, sc); wf(v_sy, sc); wf(v_scale, sc);
            done = true;
            log("aspect fit: screen %.0fx%.0f -> logical canvas %.1fx%.1f, uniform scale %.4f", W, H, lw, lh, sc);
        }, true);
    } else if (am == "stretch") log("aspect mode: stretch (original behaviour)");
}
}  // namespace rt
