// SPDX-License-Identifier: MIT
// Copyright (c) 2026 glawks
// Adapted from Expanded Quick Select dev.15 / Native+ generated atlas format.
#pragma once
#include "openrac/mod.hpp"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>
namespace npfonts {
struct Glyph { int x,y,w,h,left,top; float advance; };
struct Atlas { int w=0,h=0,line=0; const Glyph* glyphs=nullptr; const unsigned char* runs=nullptr; std::size_t size=0; };
}
#include "nativeplus_fonts_generated.h"
static_assert(npfonts::oxanium.w > 0 && npfonts::oxanium.h > 0 && npfonts::oxanium.line > 0,
              "Oxanium atlas must be present in the build");
namespace gc_weapon_wheel {
class OverlayLabel {
    struct Snapshot { float x=0,y=0; unsigned fade=0; std::string message; };
    std::mutex mutex;
    Snapshot state;
    int image=0;
    bool ready=false;
    static const npfonts::Glyph& glyph(unsigned char c) {
        return npfonts::oxanium.glyphs[(c>=32 && c<=126 ? c : '?')-32];
    }
    static int upload(openrac::Mod& mod) {
        const auto& a=npfonts::oxanium;
        if (!a.glyphs || !a.runs || a.w<=0 || a.h<=0 || a.line<=0 || !mod.has_overlay_images()) return 0;
        const auto pixels=static_cast<std::size_t>(a.w)*a.h;
        std::vector<std::uint8_t> rgba(pixels*4,255);
        std::size_t pos=0;
        if (a.size%2) return 0;
        for(std::size_t i=0;i<a.size;i+=2) {
            const auto n=a.runs[i];
            if (!n || pos+n>pixels) return 0;
            for(unsigned j=0;j<n;++j) { rgba[4*pos+3]=a.runs[i+1]; ++pos; }
        }
        return pos==pixels ? mod.overlay_image_create(a.w,a.h,rgba.data(),true) : 0;
    }
    static void render_cb(void* user,const openrac_overlay* o) {
        static_cast<OverlayLabel*>(user)->draw(o);
    }
    void draw(const openrac_overlay* o) {
        if (!openrac::overlay_has_images(o) || openrac::overlay_layer(o)!=OPENRAC_OVERLAY_LAYER_TOP) return;
        Snapshot snap;
        { std::lock_guard<std::mutex> guard(mutex); if (!ready) return; snap=state; }
        if (!snap.fade || snap.message.empty()) return;
        const auto& a=npfonts::oxanium;
        const float aspect=o->aspect>0.1f ? o->aspect : 16.f/9.f;
        constexpr float height=14.f;
        const float sy=height/a.line, sx=sy*512.f/(448.f*aspect);
        float width=0; int top=a.line;
        for(unsigned char c:snap.message) { const auto& g=glyph(c); width+=g.advance*sx; if(g.w&&g.h) top=std::min(top,g.top); }
        const float center=256.f+(snap.x-256.f)*std::min(1.f,(4.f/3.f)/aspect);
        const float start=std::clamp(center-width*.5f,2.f,std::max(2.f,510.f-width));
        constexpr float label_drop=22.f;
        const float y=std::min(snap.y+label_drop-top*sy,448.f-height-2.f);
        const auto alpha=static_cast<std::uint32_t>((snap.fade*255u+4u)/8u);
        const float xpixel=512.f/(448.f*aspect);
        auto pass=[&](float dx,float dy,std::uint32_t colour) {
            float pen=start+dx;
            for(unsigned char c:snap.message) {
                const auto& g=glyph(c);
                if (g.w&&g.h) {
                    float l=pen+g.left*sx,t=y+dy+g.top*sy,r=l+g.w*sx,b=t+g.h*sy;
                    if(l>=0 && t>=0 && r<=512 && b<=448) {
                        const float xy[]={l,t,r,t,l,b,r,b};
                        const float u=float(g.x)/a.w,v=float(g.y)/a.h,u2=float(g.x+g.w)/a.w,v2=float(g.y+g.h)/a.h;
                        const float uv[]={u,v,u2,v,u,v2,u2,v2};
                        o->image_quad(o->context,image,xy,uv,colour);
                    }
                }
                pen+=g.advance*sx;
            }
        };
        pass(xpixel,1.f,(alpha*9u/10u));
        pass(0.f,0.f,0xffffff00u|alpha);
    }
public:
    void init(openrac::Mod& mod) {
        image=upload(mod);
        if (image>0) {
            const bool registered=mod.on_overlay_phases(render_cb,this,OPENRAC_OVERLAY_PLAYING|OPENRAC_OVERLAY_MENU);
            { std::lock_guard<std::mutex> guard(mutex); ready=registered; }
            if(!registered) {mod.overlay_image_destroy(image);image=0;}
        }
        mod.info(std::string("Weapon Wheel Pause dev.10: Oxanium overlay ")+(ready?"ready":"unavailable; native text fallback"));
    }
    bool publish(float x,float y,unsigned fade,const std::string& message) {
        std::lock_guard<std::mutex> guard(mutex);
        if (!ready || !std::isfinite(x) || !std::isfinite(y) || x<-512 || x>1024 || y<0 || y>448 || fade>8) return false;
        state={x,y,fade,message};return true;
    }
    void clear() { std::lock_guard<std::mutex> guard(mutex); state={}; }
};
}
