// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 glawks
//
// The pictures of mods' weapons the layer kept before the pause (gc/rac1_shim.cpp, keep_pictures),
// drawn over the ring while the game's HUD does not have them.
#pragma once
#include "openrac/mod.hpp"
#include "gc/rac1_shim.hpp"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <utility>
#include <vector>
namespace gc_weapon_wheel {
class OverlayPictures {
    struct Kept { gc::HudPicture picture; int image=0; };
    struct Shown { int image=0; float x=0,y=0,w=0,h=0; std::uint32_t colour=0; };
    openrac::Mod* mod=nullptr;
    std::map<std::int32_t,Kept> kept;
    int age=-1;
    bool ready=false;
    std::mutex mutex;
    std::vector<Shown> shown;
    static void render_cb(void* user,const openrac_overlay* o) { static_cast<OverlayPictures*>(user)->draw(o); }
    void draw(const openrac_overlay* o) {
        if (!openrac::overlay_has_images(o) || openrac::overlay_layer(o)!=OPENRAC_OVERLAY_LAYER_TOP) return;
        std::vector<Shown> now;
        { std::lock_guard<std::mutex> guard(mutex); now=shown; }
        // The game's 2D keeps its 4:3 shape in the middle of a wider picture (as OverlayLabel).
        const float aspect=o->aspect>0.1f ? o->aspect : 16.f/9.f;
        const float across=std::min(1.f,(4.f/3.f)/aspect);
        for (const Shown& s:now) {
            const float x=256.f+(s.x-256.f)*across,w=s.w*across*.5f,h=s.h*.5f;
            const float xy[]={x-w,s.y-h,x+w,s.y-h,x-w,s.y+h,x+w,s.y+h};
            const float uv[]={0,0,1,0,0,1,1,1};
            o->image_quad(o->context,s.image,xy,uv,s.colour);
        }
    }
    void set(std::vector<Shown> next) { std::lock_guard<std::mutex> guard(mutex); shown=std::move(next); }
public:
    void init(openrac::Mod& m) {
        mod=&m;
        ready=m.has_overlay_images() && m.on_overlay_phases(render_cb,this,OPENRAC_OVERLAY_PLAYING|OPENRAC_OVERLAY_MENU);
    }
    // A copy of the picture is uploaded only when it changed.
    bool keep(const gc::HudPicture& p) {
        if (!ready) return false;
        Kept& k=kept[p.icon];
        if (k.image>0 && k.picture.width==p.width && k.picture.height==p.height && k.picture.rgba==p.rgba) return true;
        const int image=mod->overlay_image_create(p.width,p.height,p.rgba.data(),true);
        if (image<=0) return k.image>0;
        if (k.image>0) { set({}); mod->overlay_image_destroy(k.image); }
        k={p,image};
        return true;
    }
    // `lines`: the height of the game's picture (448, or 512 on PAL). An empty list takes them off.
    void show(const std::vector<gc::ShownPicture>& pictures,int lines) {
        const float sy=(lines==448 || lines==512) ? 448.f/lines : 1.f;
        std::vector<Shown> next;
        for (const auto& p:pictures) {
            const auto it=kept.find(p.icon);
            if (it==kept.end() || it->second.image<=0) continue;
            const auto& k=it->second;
            // The game's 128 is opaque.
            const auto alpha=static_cast<std::uint32_t>(std::clamp(p.alpha,0,128)*255/128);
            next.push_back({k.image,static_cast<float>(p.x),p.y*sy,static_cast<float>(k.picture.width),
                            k.picture.height*sy,0xffffff00u|alpha});
        }
        age=next.empty() ? -1 : 0;
        set(std::move(next));
    }
    // Once a frame: what the wheel no longer draws comes off, with a frame of slack.
    void frame() { if (age>=0 && ++age>2) { age=-1; set({}); } }
};
}
