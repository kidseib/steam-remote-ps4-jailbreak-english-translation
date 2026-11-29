#include "steamlink/ui.hpp"
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

// Host-side preview: renders representative states of every page into BGRA
// files so the layout can be inspected (and compared against the reference
// recording) without a console. Usage:
//   ui-preview ASSET_DIRECTORY OUTPUT_PREFIX
int main(int argc,char** argv) {
    if(argc!=3) { std::cerr<<"Usage: ui-preview ASSET_DIRECTORY OUTPUT_PREFIX\n"; return 1; }
    steamlink::UiAssets assets;
    auto load=[&](const char* name,std::vector<std::uint8_t>& bytes) {
        std::ifstream file(std::string(argv[1])+"/"+name,std::ios::binary);
        if(!file) return false;
        bytes.assign(std::istreambuf_iterator<char>(file),{});
        return true;
    };
    if(!load("ui-background.bgra",assets.background) || !load("ui-font-alpha.bin",assets.font)) return 1;
    if(!steamlink::ui_assets_valid(assets)) { std::cerr<<"invalid assets\n"; return 1; }
    const std::size_t count=std::size_t(steamlink::ui_width)*steamlink::ui_height;
    std::vector<std::uint32_t> pixels(count);
    const auto write=[&](const std::string& name) {
        std::ofstream output(std::string(argv[2])+name+".bgra",std::ios::binary);
        output.write(reinterpret_cast<const char*>(pixels.data()),std::streamsize(pixels.size()*4));
        return output.good();
    };
    steamlink::UiState base;
    base.searching=false;
    base.host_found=true;
    base.streaming_advertised=true;
    base.controller_connected=true;
    base.hostname="STEAM-PC";
    base.address="192.168.0.10";
    base.host_port=27036;
    base.host_count=2;
    base.selected_host=0;
    base.hosts={{"STEAM-PC","192.168.0.10",true,true},{"STEAM-NOTE","192.168.0.11",true,false}};
    base.paired=true;
    base.diagnostic_result=0;
    base.audio_enabled=true;
    base.net_test=steamlink::NetTestState::good;
    base.net_test_ms=4;
    bool ok=true;
    {
        auto state=base;
        state.notice="Paired with STEAM-PC. Press X to start streaming.";
        ok=ok && steamlink::ui_render(pixels.data(),pixels.size(),assets,state) && write("home");
    }
    {
        auto state=base;
        state.page=steamlink::UiPage::computers;
        state.searching=true;
        state.queries=4;
        state.tick=3;
        ok=ok && steamlink::ui_render(pixels.data(),pixels.size(),assets,state) && write("computers-searching");
    }
    {
        auto state=base;
        state.page=steamlink::UiPage::computers;
        state.focus=1;
        ok=ok && steamlink::ui_render(pixels.data(),pixels.size(),assets,state) && write("computers-list");
    }
    {
        auto state=base;
        state.page=steamlink::UiPage::pairing;
        state.pin="7042";
        state.pair_status=steamlink::PairStatus::waiting;
        ok=ok && steamlink::ui_render(pixels.data(),pixels.size(),assets,state) && write("pairing");
    }
    {
        auto state=base;
        state.page=steamlink::UiPage::settings;
        state.audio_active=true;
        state.audio_fifo_ms=21;
        state.stream_fps=60;
        state.input_latency_ms=4;
        ok=ok && steamlink::ui_render(pixels.data(),pixels.size(),assets,state) && write("settings");
    }
    {
        auto state=base;
        state.page=steamlink::UiPage::presets;
        state.focus=1;
        ok=ok && steamlink::ui_render(pixels.data(),pixels.size(),assets,state) && write("presets");
    }
    {
        auto state=base;
        state.page=steamlink::UiPage::advanced;
        state.focus=10;
        state.audio_active=true;
        state.audio_fifo_ms=21;
        state.audio_packets=1024;
        state.audio_underflows=2;
        state.input_latency_ms=4;
        ok=ok && steamlink::ui_render(pixels.data(),pixels.size(),assets,state) && write("advanced");
    }
    {
        auto state=base;
        state.page=steamlink::UiPage::connecting;
        state.session_ready=true;
        state.video_started=true;
        state.audio_active=true;
        state.tick=2;
        ok=ok && steamlink::ui_render(pixels.data(),pixels.size(),assets,state) && write("connecting");
    }
    {
        // Overlay over a synthetic picture: a blue-ish gradient stands in for
        // the decoded video frame.
        auto state=base;
        state.page=steamlink::UiPage::streaming;
        state.stream_overlay=true;
        state.audio_active=true;
        state.audio_fifo_ms=21;
        state.stream_fps=60;
        state.input_latency_ms=4;
        state.video_queue=1;
        for(int y=0;y<steamlink::ui_height;++y)
            for(int x=0;x<steamlink::ui_width;++x) {
                const auto r=std::uint32_t(40+x*120/steamlink::ui_width);
                const auto g=std::uint32_t(90+y*90/steamlink::ui_height);
                const auto b=std::uint32_t(160+((x+y)%64));
                pixels[std::size_t(y)*steamlink::ui_width+x]=0xff000000u|(r<<16)|(g<<8)|b;
            }
        steamlink::ui_render_overlay(pixels.data(),pixels.size(),assets,state);
        ok=ok && write("overlay");
    }
    if(!ok) { std::cerr<<"render failed\n"; return 1; }
    std::cout<<"UI previews written with prefix "<<argv[2]<<"\n";
    return 0;
}
