#include "steamlink/ui.hpp"
#include "steamlink/build_info.hpp"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace steamlink {
namespace {
constexpr unsigned settings_about_focus = 9;
constexpr unsigned settings_item_count = settings_about_focus + 1;
constexpr const char* overlay_labels[] = {
    "Back to Steam", "End Stream", "Recover Picture", "Resume", "Menu audio", "Reconnect to PC",
};
constexpr unsigned overlay_item_count = sizeof(overlay_labels)/sizeof(overlay_labels[0]);

// ---- Design tokens ---------------------------------------------------------
// One place for the Steam Link look: deep blue gradient background, translucent
// blue cards, a single accent blue for the primary action and cyan for the
// selection highlight. Values are authored in the 1280x720 design space.
namespace theme {
constexpr std::uint32_t text = 0xffffffff;
constexpr std::uint32_t text_dim = 0xffb9d5e8;
constexpr std::uint32_t text_faint = 0xff8fb4cd;
constexpr std::uint32_t accent = 0xff1aa6f5;
constexpr std::uint32_t accent_dark = 0xff0f7cc4;
constexpr std::uint32_t selection = 0xff5fd0ff;
constexpr std::uint32_t card = 0xff114a78;
constexpr std::uint32_t card_hi = 0xff17629b;
constexpr std::uint32_t panel = 0xff0b3054;
constexpr std::uint32_t panel_line = 0xff2f7fb5;
constexpr std::uint32_t ok = 0xff63c831;
constexpr std::uint32_t warn = 0xffddb349;
constexpr std::uint32_t error = 0xffff7a7a;
constexpr std::uint32_t off = 0xff6b7c8a;
}

// ---- Primitives ------------------------------------------------------------
void pixel_device(std::uint32_t* p,int x,int y,std::uint32_t color) {
    if (x>=0 && x<ui_width && y>=0 && y<ui_height) p[y*ui_width+x] = color;
}
// Alpha-blended device pixel (same arithmetic as the text renderer).
void blend_pixel_device(std::uint32_t* p,int x,int y,std::uint32_t color,unsigned alpha) {
    if (!alpha || x<0 || x>=ui_width || y<0 || y>=ui_height) return;
    if (alpha>=255) { p[y*ui_width+x]=color; return; }
    auto& dest=p[y*ui_width+x];
    const auto channel=[&](unsigned shift) {
        return ((((color>>shift)&255)*alpha+((dest>>shift)&255)*(255-alpha))/255)<<shift;
    };
    dest=0xff000000u|channel(16)|channel(8)|channel(0);
}
// Coverage of a one-pixel feathered edge: `inside` is the distance in pixels
// from the shape boundary, positive inside. The circles, rings and arcs used to
// be binary tests, which left visibly jagged edges on the console; the band is
// only ~2 px wide, so the cost stays negligible.
unsigned edge_coverage(float inside) {
    const float value=inside+0.5f;
    return unsigned((value<=0.f?0.f:(value>=1.f?1.f:value))*255.f+0.5f);
}
void rectangle(std::uint32_t* p,int x,int y,int w,int h,std::uint32_t color) {
    const int x0=ui_scale_x(x),y0=ui_scale_y(y),x1=ui_scale_x(x+w),y1=ui_scale_y(y+h);
    for(int row=std::max(y0,0);row<std::min(y1,ui_height);++row)
        for(int col=std::max(x0,0);col<std::min(x1,ui_width);++col) p[row*ui_width+col]=color;
}
// Vertical gradient panel: interpolates two colors per scanline.
void gradient_rectangle(std::uint32_t* p,int x,int y,int w,int h,
                        std::uint32_t top,std::uint32_t bottom) {
    const int x0=ui_scale_x(x),x1=ui_scale_x(x+w);
    const int y0=ui_scale_y(y),y1=ui_scale_y(y+h);
    for(int row=std::max(y0,0);row<std::min(y1,ui_height);++row) {
        const unsigned t=unsigned((row-y0)*255/std::max(y1-y0,1));
        const auto mix=[&](unsigned shift) {
            const unsigned a=(top>>shift)&255,b=(bottom>>shift)&255;
            return ((a*(255-t)+b*t)/255)<<shift;
        };
        const auto color=0xff000000u|mix(16)|mix(8)|mix(0);
        for(int col=std::max(x0,0);col<std::min(x1,ui_width);++col) p[row*ui_width+col]=color;
    }
}
void border_color(std::uint32_t* p,int x,int y,int w,int h,int thickness,std::uint32_t color) {
    rectangle(p,x,y,w,thickness,color); rectangle(p,x,y+h-thickness,w,thickness,color);
    rectangle(p,x,y,thickness,h,color); rectangle(p,x+w-thickness,y,thickness,h,color);
}
void circle(std::uint32_t* p,int x,int y,int radius,std::uint32_t color) {
    const int cx=ui_scale_x(x),cy=ui_scale_y(y),r=ui_scale_x(radius);
    const float rf=float(r);
    for(int dy=-r-1;dy<=r+1;++dy) for(int dx=-r-1;dx<=r+1;++dx) {
        const float dist=std::sqrt(float(dx*dx+dy*dy));
        const unsigned alpha=edge_coverage(rf-dist);
        if(alpha) blend_pixel_device(p,cx+dx,cy+dy,color,alpha);
    }
}
// Ring segment: the workhorse for wifi arcs, the gear, the spinner and the
// question mark. Angles are degrees on screen axes (0 = right, growing down).
// The band is feathered radially and along both ends, so the spinner and the
// wifi arcs stop looking jagged.
void arc(std::uint32_t* p,int x,int y,int radius,int thickness,std::uint32_t color,
         float from_deg,float to_deg) {
    const int cx=ui_scale_x(x),cy=ui_scale_y(y),r=ui_scale_x(radius),t=std::max(ui_scale_x(thickness),2);
    const auto normalize=[](float a) { while(a<0) a+=360.f; while(a>=360.f) a-=360.f; return a; };
    const float a0=normalize(from_deg);
    const float raw=to_deg-from_deg;
    float span=normalize(raw);
    if(span<=0.f && raw!=0.f) span=360.f;   // a full ring (0..360)
    const float rf=float(r),half=float(t)*0.5f;
    const float px_per_deg=rf*0.01745329f;
    for(int dy=-r-t-1;dy<=r+t+1;++dy) for(int dx=-r-t-1;dx<=r+t+1;++dx) {
        const float dist=std::sqrt(float(dx*dx+dy*dy));
        const unsigned radial=edge_coverage(std::min(dist-(rf-half),(rf+half)-dist));
        if(!radial) continue;
        const float angle=normalize(std::atan2(float(dy),float(dx))*57.29578f);
        const float along=normalize(angle-a0);
        const float to_end=std::min(along,span-along);
        const unsigned angular=px_per_deg>0.f?edge_coverage(to_end*px_per_deg):255u;
        const unsigned alpha=radial*angular/255u;
        if(alpha) blend_pixel_device(p,cx+dx,cy+dy,color,alpha);
    }
}
void ring(std::uint32_t* p,int x,int y,int radius,int thickness,std::uint32_t color) {
    arc(p,x,y,radius,thickness,color,0,360);
}
void line(std::uint32_t* p,int x0,int y0,int x1,int y1,int thickness,std::uint32_t color) {
    const int ax=ui_scale_x(x0),ay=ui_scale_y(y0),bx=ui_scale_x(x1),by=ui_scale_y(y1);
    const int t=std::max(ui_scale_x(thickness),2);
    const int minx=std::min(ax,bx)-t-1,maxx=std::max(ax,bx)+t+1;
    const int miny=std::min(ay,by)-t-1,maxy=std::max(ay,by)+t+1;
    const float dx=float(bx-ax),dy=float(by-ay);
    const float length_sq=dx*dx+dy*dy;
    const float half=float(t)*0.5f;
    for(int py=miny;py<=maxy;++py) for(int px=minx;px<=maxx;++px) {
        float t01=length_sq>0?((px-ax)*dx+(py-ay)*dy)/length_sq:0;
        t01=std::max(0.f,std::min(1.f,t01));
        const float nx=ax+t01*dx,ny=ay+t01*dy;
        const float dist=std::sqrt(float((px-nx)*(px-nx)+(py-ny)*(py-ny)));
        const unsigned alpha=edge_coverage(half-dist);
        if(alpha) blend_pixel_device(p,px,py,color,alpha);
    }
}
void triangle_right(std::uint32_t* p,int x,int y,int w,int h,std::uint32_t color) {
    const int x0=ui_scale_x(x),y0=ui_scale_y(y);
    const int pw=ui_scale_x(w),ph=ui_scale_y(h);
    for(int row=0;row<ph;++row) {
        const int half=ph/2;
        const int span=pw-std::abs(row-half)*pw/std::max(half,1);
        for(int col=0;col<span;++col) pixel_device(p,x0+col,y0+row,color);
    }
}
// Icon negative space: everything drawn with the panel color reads as a cutout.
void icon_monitor(std::uint32_t* p,int x,int y,int s,std::uint32_t color) {
    const int w=s,h=s*3/4;
    border_color(p,x,y,w,h,3,color);
    rectangle(p,x+w/2-s/10,y+h,s/5,3,color);
    rectangle(p,x+w/2-s/4,y+h+3,s/2,3,color);
    rectangle(p,x+6,y+6,w/4,3,color);
}
void icon_gamepad(std::uint32_t* p,int x,int y,int s,std::uint32_t color,std::uint32_t cut) {
    const int r=s/3,cy=y+s/2;
    circle(p,x+r,cy,r,color);
    circle(p,x+s-r,cy,r,color);
    rectangle(p,x+r,cy-r,s-2*r,2*r,color);
    rectangle(p,x+r,cy-r/2,s-2*r,r,color);
    // D-pad and face buttons in the negative space.
    rectangle(p,x+r-s/8,cy-s/16,s/4,s/8,cut);
    rectangle(p,x+r-s/16,cy-s/8,s/8,s/4,cut);
    circle(p,x+s-r-s/6,cy-s/8,s/12,cut);
    circle(p,x+s-r+s/10,cy+s/10,s/12,cut);
}
void icon_wifi(std::uint32_t* p,int x,int y,int s,std::uint32_t color) {
    const int cx=x+s/2,cy=y+s*3/4;
    arc(p,cx,cy,s/2,4,color,205,335);
    arc(p,cx,cy,s/3,4,color,205,335);
    arc(p,cx,cy,s/6,4,color,205,335);
    circle(p,cx,cy,3,color);
}
void icon_gear(std::uint32_t* p,int x,int y,int s,std::uint32_t color,std::uint32_t cut) {
    const int cx=x+s/2,cy=y+s/2;
    for(unsigned i=0;i<8;++i) {
        const float angle=float(i)*45.f*0.01745329f;
        const int tx=cx+int(std::cos(angle)*float(s)/2.6f);
        const int ty=cy+int(std::sin(angle)*float(s)/2.6f);
        rectangle(p,tx-s/10,ty-s/10,s/5,s/5,color);
    }
    circle(p,cx,cy,s/2-s/8,color);
    circle(p,cx,cy,s/5,cut);
}
void icon_speaker(std::uint32_t* p,int x,int y,int s,std::uint32_t color) {
    const int cy=y+s/2;
    rectangle(p,x,cy-s/6,s/4,s/3,color);
    for(int i=0;i<s/4;++i) rectangle(p,x+s/4+i,cy-s/4+i*2,1,s/2-i*4,color);
    arc(p,x+s/2,cy,s/3,3,color,300,420);
    arc(p,x+s/2,cy,s/2,3,color,300,420);
}
void icon_check(std::uint32_t* p,int x,int y,int s,std::uint32_t color) {
    line(p,x+s/8,y+s/2,x+s/2,y+s*7/8,4,color);
    line(p,x+s/2,y+s*7/8,x+s*7/8,y+s/8,4,color);
}
void icon_chevron_left(std::uint32_t* p,int x,int y,int s,std::uint32_t color) {
    line(p,x+s*3/4,y,x+s/4,y+s/2,4,color);
    line(p,x+s/4,y+s/2,x+s*3/4,y+s,4,color);
}
void icon_chevron_right(std::uint32_t* p,int x,int y,int s,std::uint32_t color) {
    line(p,x+s/4,y,x+s*3/4,y+s/2,4,color);
    line(p,x+s*3/4,y+s/2,x+s/4,y+s,4,color);
}
void status_dot(std::uint32_t* p,int x,int y,std::uint32_t color) {
    circle(p,x,y,10,color);
    circle(p,x,y,6,0xff0b3054);
    circle(p,x,y,4,color);
}

// ---- Text ------------------------------------------------------------------
// Bilinear sample of one glyph cell; keeps small captions and big titles
// smooth without shipping a second atlas.
unsigned sample_atlas(const std::vector<std::uint8_t>& font,unsigned sx,unsigned sy,float ax,float ay) {
    const int x0=int(std::floor(ax)),y0=int(std::floor(ay));
    const float fx=ax-float(x0),fy=ay-float(y0);
    const auto at=[&](int cx,int cy) -> unsigned {
        if(cx<0 || cy<0 || cx>=ui_font_cell || cy>=ui_font_cell) return 0;
        return font[(sy+unsigned(cy))*ui_font_atlas_width+sx+unsigned(cx)];
    };
    const float top=float(at(x0,y0))*(1.f-fx)+float(at(x0+1,y0))*fx;
    const float bottom=float(at(x0,y0+1))*(1.f-fx)+float(at(x0+1,y0+1))*fx;
    return unsigned(top*(1.f-fy)+bottom*fy+0.5f);
}
void text_scaled(std::uint32_t* pixels,const UiAssets& assets,const std::string& value,
                 int x,int y,std::uint32_t color,float scale,unsigned limit) {
    unsigned n=0;
    const int advance=int(17.f*scale+0.5f);
    for(unsigned char raw : value) {
        if(n++>=limit) break;
        const unsigned c=raw>=32 && raw<=126 ? raw : '?';
        const unsigned index=c-32,sx=(index%16)*ui_font_cell,sy=(index/16)*ui_font_cell;
        const int ox=ui_scale_x(x),oy=ui_scale_y(y);
        const auto blend=[&](int px,int py,unsigned alpha) {
            if(!alpha || px<0 || py<0 || px>=ui_width || py>=ui_height) return;
            auto& dest=pixels[py*ui_width+px];
            const auto channel=[&](unsigned shift) {
                return ((((color>>shift)&255)*alpha+((dest>>shift)&255)*(255-alpha))/255)<<shift;
            };
            dest=0xff000000|channel(16)|channel(8)|channel(0);
        };
        if(scale==1.f) {
            for(int row=0;row<ui_font_cell;++row) for(int col=0;col<ui_font_cell;++col)
                blend(ox+col,oy+row,assets.font[(sy+unsigned(row))*ui_font_atlas_width+sx+unsigned(col)]);
        } else {
            const int span=int(ui_font_cell*scale+0.5f);
            for(int row=0;row<span;++row) for(int col=0;col<span;++col) {
                const float ax=(float(col)+0.5f)/scale-0.5f;
                const float ay=(float(row)+0.5f)/scale-0.5f;
                blend(ox+col,oy+row,sample_atlas(assets.font,sx,sy,ax,ay));
            }
        }
        x+=advance;
    }
}
// Draw one glyph scaled up with nearest-neighbor blocks (used for the PIN).
// The atlas cell is ui_font_cell device pixels, so `scale` device pixels per
// atlas pixel give a glyph `scale` times the atlas size; the PIN callers scale
// the design box by the same factor.
void glyph_scaled(std::uint32_t* pixels,const UiAssets& assets,char raw,int x,int y,int scale,std::uint32_t color) {
    const unsigned c=raw>=32 && raw<=126 ? static_cast<unsigned char>(raw) : unsigned('?');
    const unsigned index=c-32, sx=(index%16)*ui_font_cell, sy=(index/16)*ui_font_cell;
    const int ox=ui_scale_x(x),oy=ui_scale_y(y);
    for(int row=0;row<ui_font_cell;++row) for(int col=0;col<ui_font_cell;++col) {
        if(!assets.font[(sy+unsigned(row))*ui_font_atlas_width+sx+unsigned(col)]) continue;
        for(int dy=0;dy<scale;++dy) for(int dx=0;dx<scale;++dx)
            pixel_device(pixels,ox+col*scale+dx,oy+row*scale+dy,color);
    }
}
constexpr float scale_caption = 0.55f;
constexpr float scale_body = 1.0f;
constexpr float scale_title = 1.7f;
int width_body(const std::string& value) { return int(value.size())*17; }
int width_caption(const std::string& value) { return int(value.size())*9; }
void text_body(std::uint32_t* p,const UiAssets& a,const std::string& v,int x,int y,std::uint32_t color,unsigned limit=64) {
    text_scaled(p,a,v,x,y,color,scale_body,limit);
}
void text_caption(std::uint32_t* p,const UiAssets& a,const std::string& v,int x,int y,std::uint32_t color,unsigned limit=110) {
    text_scaled(p,a,v,x,y,color,scale_caption,limit);
}
void text_title(std::uint32_t* p,const UiAssets& a,const std::string& v,int x,int y,std::uint32_t color,unsigned limit=40) {
    text_scaled(p,a,v,x,y,color,scale_title,limit);
}
void text_center_body(std::uint32_t* p,const UiAssets& a,const std::string& v,int center_x,int y,std::uint32_t color) {
    text_body(p,a,v,center_x-width_body(v)/2,y,color);
}
void text_center_caption(std::uint32_t* p,const UiAssets& a,const std::string& v,int center_x,int y,std::uint32_t color) {
    text_caption(p,a,v,center_x-width_caption(v)/2,y,color);
}
std::vector<std::string> wrap(const std::string& value,std::size_t max_chars) {
    std::vector<std::string> lines;
    std::string current;
    for(const auto& word : [&value]{ std::vector<std::string> words; std::string w; for(char c:value){ if(c==' '){ if(!w.empty()) words.push_back(w); w.clear(); } else w.push_back(c);} if(!w.empty()) words.push_back(w); return words; }()) {
        if(!current.empty() && current.size()+1+word.size()>max_chars) { lines.push_back(current); current.clear(); }
        if(!current.empty()) current+=' ';
        current+=word;
    }
    if(!current.empty()) lines.push_back(current);
    return lines;
}

// ---- Shared chrome ---------------------------------------------------------
// One settings-style row: label on the left, live value on the right.
struct RowInfo {
    const char* label;
    std::string value;
    std::uint32_t color;
};
void card(std::uint32_t* p,int x,int y,int w,int h,bool selected,bool active=false) {
    gradient_rectangle(p,x,y,w,h,selected?theme::card_hi:theme::card,selected?0xff0f4571:0xff0d3c66);
    border_color(p,x,y,w,h,3,selected?theme::selection:theme::panel_line);
    if(active) border_color(p,x+6,y+6,w-12,h-12,2,theme::ok);
}
void row_panel(std::uint32_t* p,int x,int y,int w,int h,bool selected) {
    gradient_rectangle(p,x,y,w,h,selected?0xff17629b:theme::panel,selected?0xff114d7d:0xff0a2c4d);
    border_color(p,x,y,w,h,3,selected?theme::selection:theme::panel_line);
}
void back_hint(std::uint32_t* p) {
    circle(p,64,68,26,0xff0d3c66);
    border_color(p,64-26,68-26,52,52,3,theme::panel_line);
    icon_chevron_left(p,64-12,68-13,26,theme::text);
}
void page_header(std::uint32_t* p,const UiAssets& a,const std::string& title,const std::string& subtitle) {
    back_hint(p);
    text_title(p,a,title,116,40,theme::text);
    if(!subtitle.empty()) text_caption(p,a,subtitle,118,124,theme::text_dim);
}
void footer_hint(std::uint32_t* p,const UiAssets& a,const std::string& text) {
    text_scaled(p,a,text,64,668,theme::text_dim,0.75f,88);
}
void notice_strip(std::uint32_t* p,const UiAssets& a,const std::string& text,std::uint32_t color) {
    row_panel(p,64,500,1152,58,false);
    text_caption(p,a,text,88,522,color);
}
void pin_tile(std::uint32_t* p,const UiAssets& a,int x,int y,int box,char digit) {
    const int scale=2;
    const int glyph=ui_font_cell*scale*ui_design_width/ui_width;
    rectangle(p,x,y,box,box,0xff0d3a63);
    border_color(p,x,y,box,box,3,theme::selection);
    if(digit) glyph_scaled(p,a,digit,x+(box-glyph)/2,y+(box-glyph)/2,scale,theme::text);
}
std::string pair_status_text(const UiState& s) {
    switch (s.pair_status) {
    case PairStatus::idle: return "Preparing to pair...";
    case PairStatus::waiting: return "Waiting for PIN...";
    case PairStatus::in_progress: return "Enter the PIN in Steam on your PC.";
    case PairStatus::success: return "Pairing successful!";
    case PairStatus::failed: return "Pairing failed: " + s.pair_detail;
    case PairStatus::timeout: return "No response from Steam. Press X to retry.";
    }
    return {};
}
std::uint32_t pair_status_color(const UiState& s) {
    switch (s.pair_status) {
    case PairStatus::success: return theme::ok;
    case PairStatus::failed: return theme::error;
    case PairStatus::timeout: return theme::warn;
    default: return theme::text_dim;
    }
}
std::string net_test_value(const UiState& s) {
    switch (s.net_test) {
    case NetTestState::running: return "Testing...";
    case NetTestState::good: return "Good connection (" + std::to_string(s.net_test_ms) + " ms)";
    case NetTestState::limited: return "Limited connection (" + std::to_string(s.net_test_ms) + " ms)";
    case NetTestState::bad: return "Poor connection (" + std::to_string(s.net_test_ms) + " ms)";
    case NetTestState::idle: break;
    }
    return s.host_found ? "Measures PC response time" : "No PC selected";
}
std::uint32_t net_test_color(const UiState& s) {
    switch (s.net_test) {
    case NetTestState::good: return theme::ok;
    case NetTestState::limited: return theme::warn;
    case NetTestState::bad: return theme::error;
    default: return theme::text_dim;
    }
}
void draw_spinner(std::uint32_t* p,const UiState& s,int x,int y,int radius) {
    ring(p,x,y,radius,4,0xff0d3c66);
    arc(p,x,y,radius,6,theme::selection,float(s.tick*40%360),float(s.tick*40%360)+110.f);
}
} // namespace

// ---- Input -----------------------------------------------------------------
std::uint32_t UiNavigationRepeat::update(std::uint32_t pressed, std::uint32_t held,
                                         std::uint8_t stick_x, std::uint8_t stick_y,
                                         bool enabled, std::uint64_t now_us) {
    constexpr std::uint32_t up=0x10,right=0x20,down=0x40,left=0x80;
    if(!enabled) {
        direction_=0;
        return pressed;
    }
    auto direction=held&(up|right|down|left);
    if(!direction) {
        const int x=int(stick_x)-128,y=int(stick_y)-128;
        const int ax=x<0?-x:x,ay=y<0?-y:y;
        if(ax>=48 || ay>=48)
            direction=ax>ay?(x>0?right:left):(y>0?down:up);
    }
    if(direction!=direction_) {
        direction_=direction;
        repeat_at_us_=now_us+360000;
        return pressed|direction;
    }
    if(direction && now_us>=repeat_at_us_) {
        repeat_at_us_=now_us+140000;
        return pressed|direction;
    }
    return pressed;
}

void ui_refresh_computers(UiState& s, std::vector<UiHostEntry> hosts) {
    const auto old_count=s.hosts.size();
    if(s.page==UiPage::computers) {
        if(s.focus<old_count) {
            const auto& selected=s.hosts[s.focus];
            const auto& identity=selected.saved_address.empty()?selected.address:selected.saved_address;
            const auto same=[&](const auto& host) {
                const auto& address=host.saved_address.empty()?host.address:host.saved_address;
                return identity==address && selected.hostname==host.hostname;
            };
            const auto match=std::find_if(hosts.begin(),hosts.end(),same);
            s.focus=match!=hosts.end()?unsigned(match-hosts.begin()):
                unsigned(std::min<std::size_t>(s.focus,hosts.empty()?0:hosts.size()-1));
        } else if(old_count && !hosts.empty()) {
            s.focus=unsigned(hosts.size())+std::min(1u,s.focus-unsigned(old_count));
        } else {
            s.focus=0;
        }
    }
    s.hosts.swap(hosts);
}

UiAction ui_input(UiState& s,std::uint32_t pressed) {
    constexpr std::uint32_t options=0x0008,up=0x0010,right=0x0020,down=0x0040,left=0x0080,
        triangle=0x1000,circle_button=0x2000,cross=0x4000,square=0x8000,touchpad=0x100000;
    // Live session: the pad belongs to the game. Touchpad opens the local
    // overlay, which then owns the directional pad and Cross until closed.
    if(s.page==UiPage::streaming) {
        if(pressed&touchpad) {
            s.stream_overlay=!s.stream_overlay;
            s.overlay_focus=0;
            return UiAction::none;
        }
        if(!s.stream_overlay) return UiAction::none;
        if(pressed&circle_button) { s.stream_overlay=false; return UiAction::none; }
        if(pressed&(up|left)) s.overlay_focus=(s.overlay_focus+overlay_item_count-1)%overlay_item_count;
        if(pressed&(down|right)) s.overlay_focus=(s.overlay_focus+1)%overlay_item_count;
        if(pressed&cross) {
            if(s.overlay_focus==0) return UiAction::guide_pulse;
            if(s.overlay_focus==1) { s.stream_overlay=false; return UiAction::stream_end; }
            if(s.overlay_focus==2) return UiAction::recover_picture;
            if(s.overlay_focus==4) return UiAction::overlay_audio_toggle;
            if(s.overlay_focus==5) return UiAction::stream_reconnect;
            s.stream_overlay=false;
        }
        return UiAction::none;
    }
    // Circle is always "back"; on the pairing and connecting pages it also
    // cancels the operation in flight.
    if(pressed&circle_button) {
        switch(s.page) {
        case UiPage::pairing: s.page=UiPage::home; s.focus=0; return UiAction::pair_cancel;
        case UiPage::connecting: s.page=UiPage::home; s.focus=0; return UiAction::play_cancel;
        case UiPage::about:
            s.page=UiPage::settings; s.focus=settings_about_focus;
            return UiAction::none;
        case UiPage::home: return UiAction::none;
        default: s.page=UiPage::home; s.focus=0; return UiAction::none;
        }
    }
    if(pressed&triangle) { s.page=UiPage::home; s.focus=0; return UiAction::rescan; }
    if(pressed&options) { s.page=UiPage::settings; s.focus=0; return UiAction::none; }
    if(s.page==UiPage::home && (pressed&square) && s.host_count>1) return UiAction::host_next;
    if(s.page==UiPage::home) {
        if(pressed&(right|down)) s.focus=(s.focus+1)%3;
        if(pressed&(left|up)) s.focus=(s.focus+2)%3;
        if(pressed&cross) {
            if(s.focus==1) { s.page=UiPage::settings; s.focus=0; return UiAction::none; }
            if(s.focus==2) { s.page=UiPage::help; return UiAction::none; }
            if(s.host_found && s.streaming_advertised) {
                if(s.paired) { s.page=UiPage::connecting; return UiAction::play; }
                s.page=UiPage::pairing;
                return UiAction::pair;
            }
            s.page=UiPage::computers;
            s.focus=0;
            return s.searching ? UiAction::none : UiAction::rescan;
        }
        return UiAction::none;
    }
    if(s.page==UiPage::computers) {
        // While the discovery animation owns the page there are no selectable
        // items (the list and the actions only appear after the search).
        if(s.searching && s.hosts.empty()) return UiAction::none;
        const unsigned cards=unsigned(s.hosts.size());
        const unsigned actions=cards?2u:1u;
        const unsigned total=cards+actions;
        if(pressed&down) s.focus=(s.focus+1)%total;
        if(pressed&up) s.focus=(s.focus+total-1)%total;
        if((pressed&right) && cards && s.focus<cards) s.focus=cards;
        if((pressed&left) && cards && s.focus>=cards) s.focus=0;
        const bool on_pc=s.focus<cards;
        if(on_pc && s.hosts[s.focus].paired && (pressed&square)) return UiAction::host_favorite;
        if(on_pc && s.hosts[s.focus].paired && (pressed&touchpad)) return UiAction::host_rename;
        if(pressed&cross) {
            if(on_pc) return UiAction::host_select;
            if(cards && s.focus==cards) return UiAction::net_test;
            return UiAction::rescan;
        }
        return UiAction::none;
    }
    if(s.page==UiPage::pairing) {
        if(pressed&cross) return UiAction::pair_resend;
        return UiAction::none;
    }
    if(s.page==UiPage::settings) {
        if(s.focus==7 && (pressed&left)) return UiAction::touchpad_slower;
        if(s.focus==7 && (pressed&right)) return UiAction::touchpad_faster;
        if(pressed&(down|right)) s.focus=(s.focus+1)%settings_item_count;
        if(pressed&(up|left)) s.focus=(s.focus+settings_item_count-1)%settings_item_count;
        if(pressed&cross) {
            switch(s.focus) {
            case 0:
                s.page=UiPage::computers; s.focus=0;
                return (s.searching || s.host_found) ? UiAction::none : UiAction::rescan;
            case 1: s.page=UiPage::presets; s.focus=unsigned(s.video_preset); return UiAction::none;
            case 2: return UiAction::audio_toggle;
            case 3: return UiAction::net_test;
            case 4: s.page=UiPage::advanced; s.focus=0; return UiAction::none;
            case 6: return UiAction::big_picture_toggle;
            case 7: return UiAction::touchpad_mouse_cycle;
            case 8: return UiAction::cursor_size_toggle;
            case settings_about_focus: s.page=UiPage::about; s.focus=0; return UiAction::none;
            default: s.page=UiPage::help; return UiAction::none;
            }
        }
        return UiAction::none;
    }
    if(s.page==UiPage::presets) {
        if(pressed&down) s.focus=(s.focus+1)%5;
        if(pressed&up) s.focus=(s.focus+4)%5;
        if((pressed&right) && s.focus<3) s.focus=(s.focus+1)%3;
        if((pressed&left) && s.focus<3) s.focus=(s.focus+2)%3;
        if(pressed&cross) {
            if(s.focus<3) {
                s.video_preset=static_cast<VideoPreset>(s.focus);
                return UiAction::video_preset_changed;
            }
            if(s.focus==3) { s.page=UiPage::advanced; s.focus=0; return UiAction::none; }
            return UiAction::net_test;
        }
        return UiAction::none;
    }
    if(s.page==UiPage::advanced) {
        constexpr unsigned total=12;
        if(pressed&down) s.focus=(s.focus+1)%total;
        if(pressed&up) s.focus=(s.focus+total-1)%total;
        return UiAction::none;
    }
    if(s.page==UiPage::message && s.stream_retry_available && (pressed&cross))
        return UiAction::play_retry;
    if((s.page==UiPage::message || s.page==UiPage::help) && (pressed&cross)) {
        s.page=UiPage::home;
        s.focus=0;
    }
    return UiAction::none;
}

bool ui_assets_valid(const UiAssets& assets) {
    return assets.background.size()==std::size_t(ui_width)*ui_height*4 &&
        assets.font.size()==std::size_t(ui_font_atlas_width)*ui_font_atlas_height;
}
namespace {
bool host_lists_equal(const std::vector<UiHostEntry>& a,const std::vector<UiHostEntry>& b) {
    if(a.size()!=b.size()) return false;
    for(std::size_t i=0;i<a.size();++i)
        if(a[i].hostname!=b[i].hostname || a[i].address!=b[i].address ||
           a[i].streaming!=b[i].streaming || a[i].paired!=b[i].paired ||
           a[i].online!=b[i].online || a[i].favorite!=b[i].favorite || a[i].alias!=b[i].alias)
            return false;
    return true;
}
} // namespace

// Page-aware comparison: only the fields the current page actually draws are
// compared. The discovery query counter and the animation tick change every
// second, and comparing them on pages that never show them (the home screen)
// made the console re-render and re-flip the whole 1080p frame once per second
// -- the physical 0.39 run showed ui_flips growing while the home screen was
// idle. A page that does show a field must still compare it, so each branch
// mirrors its render_* function exactly.
bool ui_state_equal(const UiState& a,const UiState& b) {
    if(a.page!=b.page) return false;
    if(a.page!=UiPage::about &&
        (a.focus!=b.focus || a.video_preset!=b.video_preset || a.host_alias!=b.host_alias)) return false;
    switch(a.page) {
    case UiPage::home:
        // Hero card, three status rows and the notice strip.
        return a.searching==b.searching && a.host_found==b.host_found &&
            a.hostname==b.hostname && a.paired==b.paired && a.preferred_pc_name==b.preferred_pc_name &&
            a.controller_connected==b.controller_connected &&
            a.net_test==b.net_test && a.net_test_ms==b.net_test_ms &&
            a.notice==b.notice && a.notice_bad==b.notice_bad;
    case UiPage::computers:
        // Discovery animation (tick + query counter), the full host list and
        // the two side actions with the round-trip result.
        return a.searching==b.searching && a.tick==b.tick && a.queries==b.queries &&
            a.host_count==b.host_count && a.selected_host==b.selected_host &&
            a.hostname==b.hostname && a.address==b.address &&
            a.streaming_advertised==b.streaming_advertised && a.paired==b.paired &&
            a.net_test==b.net_test && a.net_test_ms==b.net_test_ms &&
            host_lists_equal(a.hosts,b.hosts);
    case UiPage::pairing:
        // PIN tiles, status line and the spinner while the PC answers.
        return a.tick==b.tick && a.hostname==b.hostname && a.pin==b.pin &&
            a.pair_status==b.pair_status && a.pair_detail==b.pair_detail;
    case UiPage::settings:
        return a.host_found==b.host_found && a.hostname==b.hostname &&
            a.audio_enabled==b.audio_enabled && a.audio_active==b.audio_active &&
            a.start_in_big_picture==b.start_in_big_picture &&
            a.touchpad_mouse==b.touchpad_mouse && a.small_cursor==b.small_cursor &&
            a.net_test==b.net_test && a.net_test_ms==b.net_test_ms &&
            a.stream_fps==b.stream_fps && a.input_latency_ms==b.input_latency_ms;
    case UiPage::presets:
        return a.net_test==b.net_test && a.net_test_ms==b.net_test_ms;
    case UiPage::advanced:
        return a.audio_enabled==b.audio_enabled && a.audio_active==b.audio_active &&
            a.audio_fifo_ms==b.audio_fifo_ms && a.input_latency_ms==b.input_latency_ms &&
            a.audio_packets==b.audio_packets && a.audio_underflows==b.audio_underflows;
    case UiPage::help:
        return a.hostname==b.hostname && a.address==b.address;
    case UiPage::connecting:
        // Spinner, stage text and the four negotiation steps.
        return a.tick==b.tick && a.hostname==b.hostname &&
            a.session_ready==b.session_ready && a.media_ready==b.media_ready && a.video_started==b.video_started &&
            a.stream_pending==b.stream_pending && a.stream_detail==b.stream_detail &&
            a.stream_fps==b.stream_fps && a.audio_active==b.audio_active;
    case UiPage::streaming:
        // Only the local overlay ever re-renders the session state.
        return a.stream_overlay==b.stream_overlay && a.overlay_focus==b.overlay_focus &&
            a.picture_recovery==b.picture_recovery &&
            a.mute_overlay_audio==b.mute_overlay_audio &&
            a.audio_enabled==b.audio_enabled && a.audio_active==b.audio_active &&
            a.audio_fifo_ms==b.audio_fifo_ms && a.input_latency_ms==b.input_latency_ms &&
            a.stream_fps==b.stream_fps && a.video_queue==b.video_queue &&
            a.session_ready==b.session_ready && a.media_ready==b.media_ready && a.video_started==b.video_started &&
            a.stream_pending==b.stream_pending && a.stream_detail==b.stream_detail;
    case UiPage::about: return true;
    case UiPage::message:
        return a.message_title==b.message_title && a.message_body==b.message_body &&
            a.stream_retry_available==b.stream_retry_available;
    }
    return true;
}

std::string ui_stage_text(const UiState& s) {
    if(s.video_started && s.stream_fps>0) return "Receiving video from the PC";
    if(s.media_ready || s.video_started) return "Waiting for first video frame";
    if(s.session_ready) return "Opening media connection";
    if(s.stream_pending) return "Waiting for Steam to answer";
    return s.stream_detail.empty() ? "Preparing to connect" : s.stream_detail;
}

// ---- Pages -----------------------------------------------------------------
namespace {
void render_home(std::uint32_t* p,const UiAssets& a,const UiState& s) {
    text_title(p,a,"Steam Link",64,38,theme::text);
    text_caption(p,a,"Stream Steam games from your PC",66,124,theme::text_dim);
    // Hero action: the single most important element of the screen.
    const int hero_x=64,hero_y=170,hero_w=330,hero_h=286;
    gradient_rectangle(p,hero_x,hero_y,hero_w,hero_h,theme::accent,theme::accent_dark);
    border_color(p,hero_x,hero_y,hero_w,hero_h,3,s.focus==0?theme::selection:0xff8fd8ff);
    circle(p,hero_x+hero_w/2,hero_y+92,40,0xffffffff);
    triangle_right(p,hero_x+hero_w/2-14,hero_y+92-22,30,44,theme::accent);
    text_center_body(p,a,"Start Playing",hero_x+hero_w/2,hero_y+180,0xffffffff);
    text_center_caption(p,a,s.paired?"PC paired":"First-time setup",hero_x+hero_w/2,hero_y+222,0xffe6f4ff);
    // Status rows.
    const int rx=460,rw=756,rh=96;
    struct RowInfo { const char* label; std::string value; std::uint32_t color; };
    const RowInfo rows[3]={
        {"Computer",
            s.host_found?(s.host_alias.empty()?s.hostname:s.host_alias):(s.searching?"Searching...":"No PC found"),
            s.host_found?theme::ok:(s.searching?theme::warn:theme::off)},
        {"Controller",
            s.controller_connected?"DualShock 4 ready":"Connect a controller",
            s.controller_connected?theme::ok:theme::off},
        {"Connection",
            s.host_found?(s.net_test==NetTestState::good?"Good connection ("+std::to_string(s.net_test_ms)+" ms)":
                "PC responded on the LAN"):(s.searching?"Searching for computers":"No connection"),
            s.host_found?theme::ok:(s.searching?theme::warn:theme::off)},
    };
    for(unsigned i=0;i<3;++i) {
        const int y=170+int(i)*(rh+12);
        row_panel(p,rx,y,rw,rh,false);
        if(i==0) icon_monitor(p,rx+28,y+28,44,theme::text);
        else if(i==1) icon_gamepad(p,rx+24,y+30,52,theme::text,theme::panel);
        else icon_wifi(p,rx+28,y+26,48,theme::text);
        text_body(p,a,rows[i].label,rx+110,y+16,theme::text);
        text_caption(p,a,rows[i].value,rx+112,y+56,theme::text_dim);
        status_dot(p,rx+rw-44,y+rh/2,rows[i].color);
    }
    const auto& selected_name=s.host_alias.empty()?s.hostname:s.host_alias;
    if(!s.preferred_pc_name.empty() && (!s.host_found || selected_name!=s.preferred_pc_name))
        text_caption(p,a,"Preferred PC: "+s.preferred_pc_name,64,613,theme::text_faint,90);
    if(!s.notice.empty())
        notice_strip(p,a,s.notice,s.notice_bad?theme::error:theme::ok);
    else if(s.paired)
        text_caption(p,a,"Paired with "+(s.host_alias.empty()?s.hostname:s.host_alias)+". Press X to start streaming.",64,566,theme::text_faint);
    else if(s.host_found)
        text_caption(p,a,"Press X to pair with "+(s.host_alias.empty()?s.hostname:s.host_alias)+".",64,566,theme::text_faint);
    // Settings and help buttons.
    for(unsigned i=0;i<2;++i) {
        const int cx=i==0?1128:1216,cy=74;
        const bool selected=s.focus==(i==0?1u:2u);
        circle(p,cx,cy,32,0xff0d3c66);
        border_color(p,cx-32,cy-32,64,64,3,selected?theme::selection:theme::panel_line);
        if(i==0) icon_gear(p,cx-17,cy-17,34,theme::text,0xff0d3c66);
        else {
            ring(p,cx,cy,17,3,theme::text);
            text_center_body(p,a,"?",cx-7,cy-14,theme::text);
        }
    }
    footer_hint(p,a,"X: Select | D-pad: Navigate | Square: PC | Triangle: Scan | Options: Settings");
}

void render_computers(std::uint32_t* p,const UiAssets& a,const UiState& s) {
    page_header(p,a,"Computers",s.searching?"Scanning the network for Steam PCs":"Saved and discovered Steam PCs");
    if(s.searching && s.hosts.empty()) {
        const int cx=640;
        icon_monitor(p,cx-40,236,80,theme::text);
        icon_monitor(p,cx-40,470,80,theme::text_dim);
        for(unsigned i=0;i<6;++i) {
            const bool lit=(i+s.tick)%3==0;
            circle(p,cx,330+int(i)*20,6,lit?theme::selection:0xff2c5f88);
        }
        text_center_body(p,a,"Searching for PCs running Steam...",cx,566,theme::text);
        text_center_caption(p,a,"Network scan: "+std::to_string(s.queries)+"/10",cx,606,theme::text_faint);
        footer_hint(p,a,"Triangle: Rescan  |  Circle: Back");
        return;
    }
    if(!s.hosts.empty()) {
        constexpr unsigned visible=5;
        const unsigned count=unsigned(s.hosts.size());
        const unsigned focused=std::min(s.focus,count-1);
        const unsigned first=focused>=visible?focused-visible+1:0;
        for(unsigned i=first;i<count && i<first+visible;++i) {
            const int y=166+int(i-first)*98;
            const auto& host=s.hosts[i];
            const auto name=host.alias.empty()?host.hostname:host.alias;
            const auto label=host.favorite?"* "+name:name;
            const std::string status=!host.online?"Offline or Steam closed":
                !host.streaming?"Remote Play disabled":host.paired?"Online  |  Paired":"Online  |  Pair to connect";
            card(p,64,y,560,90,s.focus==i);
            icon_monitor(p,94,y+27,40,theme::text);
            text_body(p,a,label,152,y+7,theme::text,24);
            text_caption(p,a,status,154,y+51,theme::text_dim);
            status_dot(p,599,y+46,host.online && host.streaming?theme::ok:theme::off);
        }
        // Side actions mirror the reference layout.
        const int ax=680,aw=536;
        for(unsigned i=0;i<2;++i) {
            const int y=166+int(i)*84;
            const bool selected=s.focus==count+i;
            row_panel(p,ax,y,aw,76,selected);
            text_body(p,a,i==0?"Network Test":"Rescan",ax+24,y+10,theme::text);
            text_caption(p,a,i==0?net_test_value(s):"Restarts LAN discovery",ax+26,y+44,
                i==0?net_test_color(s):theme::text_faint);
            icon_chevron_right(p,ax+aw-40,y+26,24,theme::text_dim);
        }
        if(s.net_test==NetTestState::running) draw_spinner(p,s,1200,134,16);
        footer_hint(p,a,"X: Connect  |  Square: Favorite  |  Touchpad: Rename  |  Circle: Back");
        return;
    }
    text_center_body(p,a,"No computers found",640,300,theme::text);
    text_center_caption(p,a,"Open Steam, enable Remote Play, and connect both devices to the same network.",640,344,theme::text_dim);
    const bool selected=s.focus==0;
    row_panel(p,64,430,1152,64,selected);
    text_body(p,a,"Rescan",88,442,theme::text);
    text_caption(p,a,"Scans the local network again",90,472,theme::text_faint);
    icon_chevron_right(p,1176,450,24,theme::text_dim);
    footer_hint(p,a,"X: Scan  |  Circle: Back");
}

void render_pairing(std::uint32_t* p,const UiAssets& a,const UiState& s) {
    page_header(p,a,"Pairing",s.hostname.empty()?"Pair with your computer":"Pair with "+s.hostname);
    const int box=150,gap=28;
    const int total=4*box+3*gap;
    const int first_x=(ui_design_width-total)/2;
    const int box_y=206;
    for(unsigned i=0;i<4;++i)
        pin_tile(p,a,first_x+int(i)*(box+gap),box_y,box,s.pin.size()>i?s.pin[i]:'\0');
    text_center_caption(p,a,"1. On your PC, open Steam > Settings > Remote Play",640,404,theme::text_dim);
    text_center_caption(p,a,"2. Select Pair Steam Link",640,432,theme::text_dim);
    text_center_caption(p,a,"3. Enter the PIN above in Steam",640,460,theme::text_dim);
    text_center_body(p,a,pair_status_text(s),640,510,pair_status_color(s));
    if(s.pair_status==PairStatus::in_progress) draw_spinner(p,s,640,568,22);
    footer_hint(p,a,"X: Resend request  |  Circle: Cancel");
}

void render_settings(std::uint32_t* p,const UiAssets& a,const UiState& s) {
    page_header(p,a,"Settings",s.paired?"Profile: "+(s.host_alias.empty()?s.hostname:s.host_alias):
        "Default settings  |  Version " STEAMLINK_BUILD_VERSION);
    struct CardInfo { const char* label; std::string value; int icon; };
    const CardInfo cards[3]={
        {"Computer",s.host_found?(s.host_alias.empty()?s.hostname:s.host_alias):"No PC",0},
        {"Streaming",video_profile(s.video_preset).name,1},
        {"Audio",s.audio_enabled?(s.audio_active?"48 kHz PCM active":"PCM 48 kHz"):"Off",2},
    };
    for(unsigned i=0;i<3;++i) {
        const int x=64+int(i)*320,y=166;
        const bool selected=s.focus==i;
        card(p,x,y,300,200,selected);
        switch(cards[i].icon) {
        case 0: icon_monitor(p,x+122,y+34,56,theme::text); break;
        case 1: triangle_right(p,x+132,y+40,32,48,theme::text); break;
        default: icon_speaker(p,x+124,y+42,52,theme::text); break;
        }
        text_center_body(p,a,cards[i].label,x+150,y+120,theme::text);
        const auto& value=cards[i].value;
        text_center_caption(p,a,value.size()>26?value.substr(0,23)+"...":value,
            x+150,y+162,theme::text_dim);
    }
    struct RowInfo { const char* label; std::string value; std::uint32_t color; };
    const RowInfo rows[]={
        {"Network Test",net_test_value(s),net_test_color(s)},
        {"Performance Info",s.stream_fps?std::to_string(s.stream_fps)+" fps  |  "+std::to_string(s.input_latency_ms)+" ms":video_profile(s.video_preset).name,theme::text_dim},
        {"Help","Connection, controller, and audio",theme::text_dim},
        {"Start in Big Picture",s.start_in_big_picture?"On":"Off (Desktop)",theme::text_dim},
        {"Touchpad Mouse",s.touchpad_mouse==0?"Off":"< "+std::to_string(s.touchpad_mouse)+"% >",theme::text_dim},
        {"Pointer Size",s.small_cursor?"Small (PS4)":"Host",theme::text_dim},
        {"About","Build details and credits",theme::text_dim},
    };
    static_assert(3+sizeof(rows)/sizeof(rows[0])==settings_item_count);
    for(unsigned i=0;i<sizeof(rows)/sizeof(rows[0]);++i) {
        const int y=374+int(i)*41;
        const bool selected=s.focus==3+i;
        row_panel(p,64,y,1152,39,selected);
        text_scaled(p,a,rows[i].label,88,y-3,theme::text,0.8f,64);
        text_caption(p,a,rows[i].value,1216-width_caption(rows[i].value)-44,y+5,rows[i].color);
        if(i<3 || 3+i==settings_about_focus) icon_chevron_right(p,1176,y+10,24,theme::text_dim);
    }
    footer_hint(p,a,s.focus==7?"Left / Right: Sensitivity  |  X: On / Off  |  Circle: Back":
        "X: Select  |  Circle: Back");
}

void render_about(std::uint32_t* p,const UiAssets& a) {
    page_header(p,a,"About","Steam Link PS4 English fork");

    const auto entry=[&](int x,int y,const char* label,const char* value) {
        text_caption(p,a,label,x,y,theme::text_dim);
        text_body(p,a,value,x,y+26,theme::text);
    };
    row_panel(p,64,170,552,374,false);
    text_body(p,a,"Build Information",92,192,theme::text);
    entry(92,252,"Version",build_version);
    entry(92,336,"Source revision",source_revision);
    entry(92,420,"PS4 title ID",ps4_title_id);

    row_panel(p,640,170,576,374,false);
    text_body(p,a,"Credits",668,192,theme::text);
    entry(668,252,"Original PS4 client","raulllima and contributors");
    entry(668,336,"English fork and maintenance","kidseib");
    entry(668,420,"AI-assisted translation and development","OpenAI Codex");

    text_caption(p,a,"Include the version and source revision when reporting a problem.",64,584,theme::text_dim);
    footer_hint(p,a,"Circle: Back to Settings");
}

void render_presets(std::uint32_t* p,const UiAssets& a,const UiState& s) {
    page_header(p,a,"Streaming Settings","Streaming quality preset");
    for(unsigned i=0;i<3;++i) {
        const auto preset=static_cast<VideoPreset>(i);
        const auto profile=video_profile(preset);
        const bool active=s.video_preset==preset;
        const int x=64+int(i)*320,y=166;
        card(p,x,y,300,240,s.focus==i,active);
        icon_monitor(p,x+118,y+34,64,theme::text);
        text_center_body(p,a,profile.name,x+150,y+140,theme::text);
        text_center_caption(p,a,std::to_string(profile.width)+"x"+std::to_string(profile.height)+
            "  |  60 fps",x+150,y+182,theme::ok);
        text_center_caption(p,a,std::to_string(profile.bitrate_kbps/1000)+
            " Mbit/s  |  H.264",x+150,y+206,theme::text_faint);
        if(active) icon_check(p,x+252,y+18,28,theme::ok);
    }
    const RowInfo rows[2]={
        {"Customize","Resolution, codec, audio, and input",theme::text_dim},
        {"Network Test",net_test_value(s),net_test_color(s)},
    };
    for(unsigned i=0;i<2;++i) {
        const int y=444+int(i)*70;
        const bool selected=s.focus==3+i;
        row_panel(p,64,y,1152,60,selected);
        text_body(p,a,rows[i].label,88,y+12,theme::text);
        text_caption(p,a,rows[i].value,1216-width_caption(rows[i].value)-44,y+20,rows[i].color);
        icon_chevron_right(p,1176,y+18,24,theme::text_dim);
    }
    footer_hint(p,a,"X: Open  |  Circle: Back");
}

void render_advanced(std::uint32_t* p,const UiAssets& a,const UiState& s) {
    page_header(p,a,"Advanced Settings","Current session values");
    const auto profile=video_profile(s.video_preset);
    const std::string rows[12][2]={
        {"Requested resolution",std::to_string(profile.width)+"x"+std::to_string(profile.height)},
        {"Frame rate","60 fps"},
        {"Requested bitrate",std::to_string(profile.bitrate_kbps/1000)+" Mbit/s"},
        {"Video codec","H.264 (hardware)"},
        {"Hardware decoding","Yes (sceVideodec2)"},
        {"Audio",s.audio_enabled?(s.audio_active?"48 kHz stereo PCM active":"48 kHz stereo PCM"):"Off"},
        {"Uncompressed audio",s.audio_enabled?"Yes":"-"},
        {"Input","Remote HID (DualShock 4)"},
        {"Connection","Direct UDP over LAN"},
        {"Audio buffer",s.audio_active?std::to_string(s.audio_fifo_ms)+" ms":"Waiting for session"},
        {"Input latency",s.input_latency_ms?std::to_string(s.input_latency_ms)+" ms":"No active session"},
        {"Audio packets",s.audio_packets?std::to_string(s.audio_packets)+" packets ("+
            std::to_string(s.audio_underflows)+" underruns)":"No active session"},
    };
    constexpr unsigned total=12,visible=10;
    const unsigned first=s.focus>=visible?s.focus-visible+1:0;
    for(unsigned i=first;i<total && i<first+visible;++i) {
        const int y=160+int(i-first)*50;
        const bool selected=s.focus==i;
        row_panel(p,64,y,1152,46,selected);
        text_body(p,a,rows[i][0],88,y+2,theme::text,48);
        text_caption(p,a,rows[i][1],1216-width_caption(rows[i][1])-28,y+15,theme::text_dim);
    }
    footer_hint(p,a,"D-pad: Navigate  |  Circle: Back");
}

void render_help(std::uint32_t* p,const UiAssets& a,const UiState& s) {
    page_header(p,a,"Help","How to connect and play");
    const std::string lines[9]={
        "Connect your PC and PS4 to the same local network.",
        "On your PC: Steam > Settings > Remote Play > Enable Remote Play.",
        "Video: Hardware-decoded H.264 at 1080p and 60 fps.",
        "Audio: 48 kHz stereo PCM through the console's main output.",
        "Controller: DualShock 4 input goes to the PC over Remote HID.",
        "Swipe to move the pointer, tap to click, or press the pad to open the overlay.",
        "Hold Options + touchpad for 1 second to end the stream.",
        "Press PS to open Steam on your PC and switch games.",
        s.hostname.empty()?"No computer paired yet.":
            "Paired computer: "+s.hostname+" ("+s.address+")",
    };
    for(unsigned i=0;i<9;++i)
        text_caption(p,a,lines[i],88,168+int(i)*42,theme::text_dim);
    footer_hint(p,a,"Circle: Back");
}

void render_connecting(std::uint32_t* p,const UiAssets& a,const UiState& s) {
    page_header(p,a,"Connecting to your computer...",s.host_alias.empty()?s.hostname:s.host_alias);
    draw_spinner(p,s,640,258,38);
    text_center_body(p,a,ui_stage_text(s),640,344,theme::text);
    struct Step { const char* label; bool done; };
    const Step steps[4]={
        {"Authorization accepted",s.session_ready},
        {"Media connection open",s.media_ready},
        {"Video received",s.stream_fps>0},
        {"Audio active",s.audio_active},
    };
    for(unsigned i=0;i<4;++i) {
        const int y=418+int(i)*44;
        if(steps[i].done) icon_check(p,520,y,26,theme::ok);
        else ring(p,533,y+13,9,3,theme::off);
        text_body(p,a,steps[i].label,576,y-2,steps[i].done?theme::text:theme::text_dim);
    }
    footer_hint(p,a,"Circle: Cancel");
}

void render_message(std::uint32_t* p,const UiAssets& a,const UiState& s) {
    page_header(p,a,s.message_title.empty()?"Notice":s.message_title,"");
    row_panel(p,64,206,1152,300,false);
    const auto lines=wrap(s.message_body.empty()?"No details.":s.message_body,96);
    for(unsigned i=0;i<lines.size() && i<6;++i)
        text_caption(p,a,lines[i],96,244+int(i)*34,theme::text_dim);
    if(s.stream_retry_available) {
        row_panel(p,64,526,460,84,true);
        text_body(p,a,"Retry this PC",88,540,theme::text);
    }
    footer_hint(p,a,s.stream_retry_available?"X: Retry  |  Circle: Back":"Circle: Back");
}

void render_streaming_page(std::uint32_t* p,const UiAssets& a,const UiState& s) {
    rectangle(p,0,0,ui_design_width,ui_design_height,0xff061b2e);
    text_center_body(p,a,"Streaming in progress",640,320,theme::text);
    text_center_caption(p,a,ui_stage_text(s),640,372,theme::text_dim);
    footer_hint(p,a,"Touchpad: Open overlay  |  Options + Touchpad: End stream");
}
} // namespace

bool ui_render(std::uint32_t* pixels,std::size_t count,const UiAssets& a,const UiState& s) {
    if(!pixels || count<std::size_t(ui_width)*ui_height || !ui_assets_valid(a)) return false;
    std::memcpy(pixels,a.background.data(),a.background.size());
    switch(s.page) {
    case UiPage::home: render_home(pixels,a,s); break;
    case UiPage::computers: render_computers(pixels,a,s); break;
    case UiPage::pairing: render_pairing(pixels,a,s); break;
    case UiPage::settings: render_settings(pixels,a,s); break;
    case UiPage::about: render_about(pixels,a); break;
    case UiPage::presets: render_presets(pixels,a,s); break;
    case UiPage::advanced: render_advanced(pixels,a,s); break;
    case UiPage::help: render_help(pixels,a,s); break;
    case UiPage::connecting: render_connecting(pixels,a,s); break;
    case UiPage::streaming:
        if(s.stream_overlay) ui_render_overlay(pixels,count,a,s);
        else render_streaming_page(pixels,a,s);
        break;
    case UiPage::message: render_message(pixels,a,s); break;
    }
    return true;
}

// Draw only the two opaque overlay panels. The display backend can cache
// them and copy just those regions onto each new video frame.
void ui_render_overlay(std::uint32_t* pixels,std::size_t count,const UiAssets& a,const UiState& s) {
    if(!pixels || count<std::size_t(ui_width)*ui_height) return;
    const auto& stats=ui_overlay_regions[0];
    const auto& menu=ui_overlay_regions[1];
    row_panel(pixels,stats.x,stats.y,stats.width,stats.height,false);
    const int sx=stats.x+28;
    text_body(pixels,a,"Connection",sx,stats.y+16,theme::text);
    const auto video=s.video_width && s.video_height
        ? std::to_string(s.video_width)+"x"+std::to_string(s.video_height)+"  |  "+
            std::to_string(s.stream_fps)+" fps"
        : "Waiting for video";
    text_caption(pixels,a,video,sx,stats.y+80,theme::text_dim);
    text_caption(pixels,a,"Picture age: "+std::to_string(s.picture_age_ms)+" ms",sx,stats.y+113,theme::text_dim);
    const std::string audio=!s.audio_enabled?"Audio: Off":s.mute_overlay_audio?"Audio muted in menu":
        s.audio_active?"Audio: PCM 48 kHz  |  "+std::to_string(s.audio_fifo_ms)+" ms buffered":"Audio: Waiting";
    text_caption(pixels,a,audio,sx,stats.y+146,theme::text_dim);
    text_caption(pixels,a,"Video gaps: "+std::to_string(s.video_gaps),sx,stats.y+179,theme::text_dim);
    text_caption(pixels,a,"Receive queue drops: "+std::to_string(s.media_queue_drops),sx,stats.y+212,theme::text_dim);
    text_caption(pixels,a,"Fresh frame requests: "+std::to_string(s.picture_recoveries),sx,stats.y+245,theme::text_dim);
    text_caption(pixels,a,"Decoder restarts: "+std::to_string(s.decoder_restarts),sx,stats.y+278,theme::text_dim);
    const char* recovery=nullptr;
    switch(s.picture_recovery) {
    case PictureRecovery::idle: break;
    case PictureRecovery::requesting: recovery="Requesting a fresh frame..."; break;
    case PictureRecovery::restarting: recovery="Restarting the video decoder..."; break;
    case PictureRecovery::recovered: recovery="Picture recovered"; break;
    case PictureRecovery::reconnect: recovery="Picture stalled. Try Reconnect to PC."; break;
    }
    if(recovery) text_caption(pixels,a,recovery,sx,stats.y+313,
        s.picture_recovery==PictureRecovery::recovered?theme::ok:theme::warn);

    row_panel(pixels,menu.x,menu.y,menu.width,menu.height,true);
    const int center=menu.x+menu.width/2;
    text_body(pixels,a,"Streaming Menu",menu.x+32,menu.y+16,theme::text);
    for(unsigned i=0;i<overlay_item_count;++i) {
        const int x=menu.x+32,y=menu.y+84+int(i)*55,w=menu.width-64,h=49;
        row_panel(pixels,x,y,w,h,s.overlay_focus==i);
        std::string label=overlay_labels[i];
        if(i==4) label+=s.mute_overlay_audio?" muted":" on";
        text_scaled(pixels,a,label,center-int(label.size())*13/2,y+4,theme::text,0.75f,64);
    }
    text_center_caption(pixels,a,"Touchpad or Circle: Close  |  X: Select",center,menu.y+430,theme::text_dim);
}
} // namespace steamlink
