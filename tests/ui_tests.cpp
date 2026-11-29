#include "steamlink/ui.hpp"
#include "steamlink/connection.hpp"
#include <cstdlib>
#include <iostream>
#include <vector>

static void check(bool condition,const char* message) {
    if(!condition) { std::cerr<<"FAIL: "<<message<<'\n'; std::exit(1); }
}
static steamlink::UiAssets assets() {
    steamlink::UiAssets a;
    a.background.resize(std::size_t(steamlink::ui_width)*steamlink::ui_height*4);
    // A fully opaque atlas makes every glyph a solid block; enough to assert
    // ink placement without shipping the real font into the test binary.
    a.font.assign(std::size_t(steamlink::ui_font_atlas_width)*steamlink::ui_font_atlas_height,0xff);
    return a;
}
static steamlink::UiState ready_state() {
    steamlink::UiState state;
    state.searching=false;
    state.host_found=true;
    state.streaming_advertised=true;
    state.hostname="STEAM-PC";
    state.address="192.168.0.10";
    state.host_port=27036;
    state.host_count=1;
    state.controller_connected=true;
    state.diagnostic_result=0;
    return state;
}
int main() {
    constexpr std::uint32_t options=0x0008,up=0x0010,right=0x0020,down=0x0040,left=0x0080,
        triangle=0x1000,circle_button=0x2000,cross=0x4000,square=0x8000,touchpad=0x100000;
    steamlink::UiNavigationRepeat navigation;
    check(navigation.update(down,down,128,128,true,1000)==down, "D-pad moves on first press");
    check(navigation.update(0,down,128,128,true,360999)==0, "D-pad waits before repeating");
    check(navigation.update(0,down,128,128,true,361000)==down, "held D-pad repeats");
    check(navigation.update(0,down,128,128,true,500999)==0, "repeats are spaced apart");
    check(navigation.update(0,down,128,128,true,501000)==down, "D-pad keeps repeating");
    check(navigation.update(0,0,130,130,true,502000)==0, "release and stick drift stop navigation");
    check(navigation.update(0,0,128,8,true,503000)==up, "left stick moves on first tilt");
    check(navigation.update(0,0,128,8,true,863000)==up, "held left stick repeats");
    check(navigation.update(0,down,128,255,false,1003000)==0, "gameplay does not synthesize navigation");
    check(navigation.update(cross,0,128,128,false,1004000)==cross, "gameplay preserves button presses");

    using steamlink::ConnectStage;
    steamlink::ConnectDeadline deadline;
    deadline.reset(1000);
    check(!deadline.failure(20000999) && deadline.failure(20001000),
        "a host that never answers reaches its own deadline");
    deadline.reset(1000);
    deadline.advance(ConnectStage::media,9000000);
    deadline.advance(ConnectStage::media,18000000);
    check(!deadline.failure(20999999) && deadline.failure(21000000),
        "accepted session times out without media and duplicate replies do not extend it");
    deadline.advance(ConnectStage::picture,21000000);
    deadline.advance(ConnectStage::media,24000000);
    check(!deadline.failure(35999999) && deadline.failure(36000000),
        "negotiated audio without a picture reaches the first-frame deadline");
    deadline.advance(ConnectStage::playing,36000000);
    check(!deadline.failure(60000000),"a playing session has no startup deadline");
    deadline.reset(60000000);
    check(deadline.stage()==ConnectStage::steam && !deadline.failure(61000000),
        "retry begins a fresh connection");
    steamlink::UiState state=ready_state();
    // Home: the hero action starts pairing when the PC is not paired yet.
    state.focus=0;
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::pair &&
          state.page==steamlink::UiPage::pairing,
        "hero action begins pairing with a streaming host");
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::pair_resend,
        "cross on the pairing page asks for a manual resend");
    check(steamlink::ui_input(state,circle_button)==steamlink::UiAction::pair_cancel &&
          state.page==steamlink::UiPage::home,
        "circle cancels pairing and returns home");
    // Paired device: the hero action opens the connecting page and plays.
    state.page=steamlink::UiPage::home; state.focus=0; state.paired=true;
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::play &&
          state.page==steamlink::UiPage::connecting,
        "paired device starts the session through the connecting page");
    check(steamlink::ui_input(state,circle_button)==steamlink::UiAction::play_cancel &&
          state.page==steamlink::UiPage::home,
        "circle cancels the connecting page");
    // Home focus ring: gear opens settings, question mark opens help.
    state.focus=0;
    steamlink::ui_input(state,right);
    check(state.focus==1 && steamlink::ui_input(state,cross)==steamlink::UiAction::none &&
          state.page==steamlink::UiPage::settings,
        "gear opens settings");
    steamlink::ui_input(state,circle_button);
    state.focus=0;
    steamlink::ui_input(state,right); steamlink::ui_input(state,right);
    check(state.focus==2 && steamlink::ui_input(state,cross)==steamlink::UiAction::none &&
          state.page==steamlink::UiPage::help,
        "question mark opens help");
    steamlink::ui_input(state,circle_button);
    check(state.page==steamlink::UiPage::home,"circle returns home from help");
    // Options opens settings from any menu page.
    check(steamlink::ui_input(state,options)==steamlink::UiAction::none &&
          state.page==steamlink::UiPage::settings,
        "options opens settings");
    check(state.start_in_big_picture,"Big Picture is enabled by default");
    state.focus=6;
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::big_picture_toggle,
        "settings can toggle the startup mode");
    auto desktop_settings=state;
    desktop_settings.start_in_big_picture=false;
    check(!steamlink::ui_state_equal(state,desktop_settings),"startup mode redraws settings");
    state.focus=7;
    check(steamlink::ui_input(state,left)==steamlink::UiAction::touchpad_slower &&
          steamlink::ui_input(state,right)==steamlink::UiAction::touchpad_faster,
        "left and right tune touchpad sensitivity");
    // Settings: cards open the computers/presets pages, audio toggles, rows act.
    state.focus=0;
    steamlink::ui_input(state,cross);
    check(state.page==steamlink::UiPage::computers,"computer card opens the list");
    state.page=steamlink::UiPage::settings;
    state.focus=1;
    steamlink::ui_input(state,cross);
    check(state.page==steamlink::UiPage::presets && state.focus==1,
        "streaming card opens the presets with 1080p focused");
    state.page=steamlink::UiPage::settings;
    state.focus=2;
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::audio_toggle,
        "audio card toggles the audio negotiation");
    state.focus=3;
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::net_test,
        "network test row requests a measurement");
    state.focus=4;
    steamlink::ui_input(state,cross);
    check(state.page==steamlink::UiPage::advanced,"performance row opens advanced");
    state.page=steamlink::UiPage::settings;
    state.focus=5;
    steamlink::ui_input(state,cross);
    check(state.page==steamlink::UiPage::help,"help row opens help");
    steamlink::ui_input(state,options);
    steamlink::ui_input(state,up);
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::none && state.page==steamlink::UiPage::about,
        "About opens from the last Settings row");
    auto updated_about=state;
    updated_about.host_alias="ROG Ally";
    check(steamlink::ui_state_equal(state,updated_about),"discovery changes leave the About page unchanged");
    steamlink::ui_input(state,circle_button);
    check(state.page==steamlink::UiPage::settings && state.focus==9,
        "About returns to its row in Settings");
    // Each preset is selectable and affects the next stream.
    state.page=steamlink::UiPage::presets;
    for (unsigned i=0;i<3;++i) {
        state.focus=i;
        check(steamlink::ui_input(state,cross)==steamlink::UiAction::video_preset_changed &&
              unsigned(state.video_preset)==i && state.page==steamlink::UiPage::presets,
              "preset selection applies without leaving the page");
    }
    check(steamlink::video_profile(steamlink::VideoPreset::wifi_720p).height==720 &&
          steamlink::video_profile(steamlink::VideoPreset::wifi_1080p).bitrate_kbps==15000,
          "Wi-Fi presets request their own resolution and bitrate");
    state.page=steamlink::UiPage::presets; state.focus=3;
    steamlink::ui_input(state,cross);
    check(state.page==steamlink::UiPage::advanced,"Personalizar opens advanced");
    state.page=steamlink::UiPage::presets; state.focus=4;
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::net_test,
        "presets page runs the network test");
    // Advanced list scrolls through every row and stays bounded.
    state.page=steamlink::UiPage::advanced; state.focus=0;
    for(unsigned i=0;i<12;++i) steamlink::ui_input(state,down);
    check(state.focus==0,"advanced focus wraps after the last row");
    steamlink::ui_input(state,up);
    check(state.focus==11,"advanced focus wraps backwards");
    // Computers page: hosts are selectable cards, then the side actions.
    state=ready_state();
    state.page=steamlink::UiPage::computers;
    state.host_count=2; state.selected_host=0; state.focus=1;
    state.hosts={{"DESKTOP-A","192.168.0.20",true,true,true,false,0,{}},{"DESKTOP-B","192.168.0.21",true,false,true,false,1,{}}};
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::host_select &&
          state.focus==1 && state.page==steamlink::UiPage::computers,
        "cross selects the focused computer");
    state.page=steamlink::UiPage::computers; state.focus=2;
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::net_test,
        "first side action is the network test");
    state.focus=3;
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::rescan,
        "second side action restarts discovery");
    state.focus=0;
    steamlink::ui_input(state,right);
    check(state.focus==2,"right switches from the cards to the actions");
    steamlink::ui_input(state,left);
    check(state.focus==0,"left switches back to the cards");
    // A saved PC retains focus if it goes offline and moves to a new IP.
    const steamlink::UiHostEntry ally{"ALLY","192.168.0.30",true,true,true,false,0,"ROG Ally","192.168.0.30"};
    auto sleeping=ally;
    sleeping.online=false;
    auto moved=ally;
    moved.address="192.168.0.40";
    const steamlink::UiHostEntry desktop{"DESKTOP","192.168.0.31",true,true};
    const steamlink::UiHostEntry laptop{"LAPTOP","192.168.0.32",true,true};
    state.hosts={ally,desktop,laptop}; state.focus=0;
    steamlink::ui_refresh_computers(state,{laptop,desktop,sleeping});
    check(state.focus==2 && !state.hosts[state.focus].online,"focus follows the offline Ally");
    steamlink::ui_refresh_computers(state,{laptop,moved,desktop});
    check(state.focus==1 && state.hosts[state.focus].address=="192.168.0.40",
        "focus follows the saved Ally to its new address");
    state.focus=4;
    steamlink::ui_refresh_computers(state,{laptop,moved});
    check(state.focus==3,"Rescan stays focused when a computer disappears");
    state.page=steamlink::UiPage::message;
    state.stream_retry_available=true;
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::play_retry &&
          state.page==steamlink::UiPage::message,"connection failure offers an explicit retry");
    steamlink::ui_input(state,circle_button);
    check(state.page==steamlink::UiPage::home,"back dismisses the connection failure");
    state.page=steamlink::UiPage::computers; state.focus=0;
    // No hosts: the page offers a real rescan and the discovery animation.
    state.hosts={{"LAPTOP","192.168.0.25",false,true,false,false,0,"ROG Ally"}};
    state.searching=true;
    check(steamlink::ui_input(state,square)==steamlink::UiAction::host_favorite &&
          steamlink::ui_input(state,touchpad)==steamlink::UiAction::host_rename,
        "saved offline PCs can be favorited or renamed during discovery");
    state.hosts.clear();
    state.host_count=0; state.host_found=false; state.focus=0;
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::none,
        "searching page does not restart discovery twice");
    check(steamlink::ui_input(state,triangle)==steamlink::UiAction::rescan &&
          state.page==steamlink::UiPage::home,
        "triangle restarts discovery from any menu page");
    state.page=steamlink::UiPage::computers;
    state.searching=false;
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::rescan,
        "empty list offers a rescan");
    // Square still cycles the host on the home screen when there is more than
    // one Steam PC on the LAN (physical 0.37 regression guard).
    state=ready_state();
    state.host_count=2;
    check(steamlink::ui_input(state,square)==steamlink::UiAction::host_next,
        "square cycles the discovered host");
    state.host_count=1;
    check(steamlink::ui_input(state,square)==steamlink::UiAction::none,
        "square is inert with a single discovered host");
    // Streaming: the pad belongs to the game until the touchpad opens the
    // overlay; the overlay owns the directions and Cross afterwards.
    state=ready_state();
    state.page=steamlink::UiPage::streaming; state.paired=true;
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::none &&
          !state.stream_overlay,
        "game keeps cross while streaming");
    check(steamlink::ui_input(state,touchpad)==steamlink::UiAction::none &&
          state.stream_overlay && state.overlay_focus==0,
        "touchpad opens the local overlay");
    steamlink::ui_input(state,down);
    check(state.overlay_focus==1,"overlay focus moves down");
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::stream_end &&
          !state.stream_overlay,
        "overlay ends the session");
    steamlink::ui_input(state,touchpad);
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::guide_pulse,
        "overlay first action pulses Guide (back to Steam)");
    check(steamlink::ui_input(state,touchpad)==steamlink::UiAction::none &&
          !state.stream_overlay,
        "touchpad closes the overlay again");
    // Rendering bounds, guards and per-page ink.
    const auto a=assets();
    const std::size_t count=std::size_t(steamlink::ui_width)*steamlink::ui_height;
    std::vector<std::uint32_t> guarded(count+2,0x12345678);
    const steamlink::UiPage pages[]={
        steamlink::UiPage::home,steamlink::UiPage::computers,steamlink::UiPage::pairing,
        steamlink::UiPage::settings,steamlink::UiPage::presets,steamlink::UiPage::advanced,
        steamlink::UiPage::help,steamlink::UiPage::connecting,steamlink::UiPage::streaming,
        steamlink::UiPage::message,steamlink::UiPage::about,
    };
    state=ready_state();
    state.hostname.assign(10000,'\xff'); // hostile length stays within bounds
    state.notice.assign(4000,'\xff');
    state.message_body.assign(4000,'\xff');
    state.pin="7042";
    state.pair_status=steamlink::PairStatus::waiting;
    state.net_test=steamlink::NetTestState::good;
    state.net_test_ms=4;
    state.audio_active=true;
    state.audio_fifo_ms=22;
    state.stream_fps=60;
    state.hosts={{"STEAM-PC","192.168.0.10",true,true},{"STEAM-NOTE","192.168.0.11",true,false}};
    state.host_count=2;
    for(const auto page : pages) {
        state.page=page;
        check(steamlink::ui_render(guarded.data()+1,count,a,state),"page renders");
        check(guarded.front()==0x12345678 && guarded.back()==0x12345678,
            "frame boundary guards hold on every page");
    }
    // The computers list must draw each discovered host, not the selected one
    // repeated (a physical run showed the same PC twice).
    {
        std::vector<std::uint32_t> first(count),second(count);
        state.page=steamlink::UiPage::computers;
        state.focus=0;
        check(steamlink::ui_render(first.data(),count,a,state),"render computers with two hosts");
        state.hosts={{"WORKSTATION-01","192.168.0.30",true,true},{"LAPTOP-02","192.168.0.31",true,false}};
        check(steamlink::ui_render(second.data(),count,a,state),"render computers with different hosts");
        std::size_t diff=0;
        for(std::size_t i=0;i<count;++i) if(first[i]!=second[i]) ++diff;
        check(diff>2000,"the list draws the actual host names, not the selected one twice");
    }
    check(steamlink::ui_render(guarded.data()+1,count-1,a,state)==false,
        "reject undersized framebuffer");
    auto broken=assets(); broken.font.pop_back();
    check(!steamlink::ui_render(guarded.data()+1,count,broken,state),
        "reject incomplete font asset");
    // PIN tiles contain glyph ink in the centred layout.
    state.page=steamlink::UiPage::pairing;
    std::vector<std::uint32_t> empty_pin(count),with_pin(count);
    state.pin.clear();
    check(steamlink::ui_render(empty_pin.data(),count,a,state),"render pairing without pin");
    state.pin="7042";
    check(steamlink::ui_render(with_pin.data(),count,a,state),"render pairing with pin");
    std::size_t ink=0;
    for(int y=steamlink::ui_scale_y(206);y<steamlink::ui_scale_y(356);++y)
        for(int x=steamlink::ui_scale_x(298);x<steamlink::ui_scale_x(448);++x)
            if(empty_pin[std::size_t(y)*steamlink::ui_width+x]!=with_pin[std::size_t(y)*steamlink::ui_width+x]) ++ink;
    check(ink>200,"PIN glyphs draw inside the first tile");
    // The overlay draws within two panels and leaves the surrounding video intact.
    std::vector<std::uint32_t> video(count,0xffffffffu);
    state.page=steamlink::UiPage::streaming;
    state.stream_overlay=true;
    state.overlay_focus=2;
    state.picture_age_ms=3000;
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::recover_picture && state.stream_overlay,
        "recover picture keeps the overlay open");
    check(steamlink::ui_render(guarded.data()+1,count,a,state),
        "the overlay renders with no live video frame");
    state.overlay_focus=0;
    steamlink::ui_input(state,up);
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::stream_reconnect &&
          state.stream_overlay,"overlay can reconnect to the current PC");
    steamlink::ui_input(state,up);
    check(steamlink::ui_input(state,cross)==steamlink::UiAction::overlay_audio_toggle &&
          state.stream_overlay, "menu audio has its own action and keeps the overlay open");
    auto audible=state;
    audible.mute_overlay_audio=false;
    check(!steamlink::ui_state_equal(state,audible),"changing menu audio redraws the overlay");
    steamlink::ui_render_overlay(video.data(),count,a,state);
    check(video[0]==0xffffffffu,"overlay preserves video outside its panels");
    for(const auto& region:steamlink::ui_overlay_regions) {
        const auto first=std::size_t(steamlink::ui_scale_y(region.y))*steamlink::ui_width+
            steamlink::ui_scale_x(region.x);
        check(video[first]!=0xffffffffu,"overlay panel border is drawn");
    }
    // Stage text follows the real negotiation state.
    state.session_ready=false; state.stream_pending=true; state.video_started=false;
    state.stream_fps=0;
    check(steamlink::ui_stage_text(state).find("Waiting for Steam")!=std::string::npos,
        "stage text reports authorization");
    state.session_ready=true;
    check(steamlink::ui_stage_text(state).find("Opening media")!=std::string::npos,
        "stage text reports negotiation");
    state.media_ready=true;
    check(steamlink::ui_stage_text(state).find("first video frame")!=std::string::npos,
        "stage text waits for the first frame");
    state.video_started=true;
    state.stream_fps=60;
    check(steamlink::ui_stage_text(state).find("Receiving")!=std::string::npos,
        "stage text reports the running video");
    // The console menu only re-renders when a field the visible page draws
    // changed (ui_state_equal); this is what stops the static screen from
    // flickering. The physical 0.39 run showed the home screen re-flipping
    // once per second because the discovery counter was compared everywhere.
    {
        steamlink::UiState base=ready_state(); // home
        steamlink::UiState same=base;
        check(steamlink::ui_state_equal(base,same),"identical states compare equal");
        same.focus=1;
        check(!steamlink::ui_state_equal(base,same),"focus change is visible");
        same=base; same.queries=8;
        check(steamlink::ui_state_equal(base,same),
            "the discovery counter does not redraw the home screen");
        same=base; same.tick=3;
        check(steamlink::ui_state_equal(base,same),
            "the animation tick does not redraw the home screen");
        same=base; same.hosts={{"A","10.0.0.1",true,true}};
        check(steamlink::ui_state_equal(base,same),
            "the host list does not redraw the home screen");
        same=base; same.net_test=steamlink::NetTestState::good; same.net_test_ms=3;
        check(!steamlink::ui_state_equal(base,same),"network test change is visible on home");
        same=base; same.notice="Streaming ended."; same.notice_bad=true;
        check(!steamlink::ui_state_equal(base,same),"notice change is visible on home");
        same=base; same.hostname="OTHER-PC";
        check(!steamlink::ui_state_equal(base,same),"computer change is visible on home");
        same=base; same.paired=true;
        check(!steamlink::ui_state_equal(base,same),"pairing change is visible on home");
        same=base; same.controller_connected=false;
        check(!steamlink::ui_state_equal(base,same),"controller change is visible on home");
        same=base; same.searching=true; same.host_found=false;
        check(!steamlink::ui_state_equal(base,same),"discovery state change is visible on home");
        // The computers page does draw the counter, the animation and the list.
        base=ready_state();
        base.page=steamlink::UiPage::computers;
        base.host_count=2;
        base.hosts={{"STEAM-PC","192.168.0.10",true,true},
                    {"STEAM-NOTE","192.168.0.11",true,false}};
        same=base; same.queries=8;
        check(!steamlink::ui_state_equal(base,same),
            "the discovery counter redraws the computers page");
        same=base; same.tick=3;
        check(!steamlink::ui_state_equal(base,same),
            "the animation tick redraws the computers page");
        same=base; same.hosts={{"A","10.0.0.1",true,true}};
        check(!steamlink::ui_state_equal(base,same),"host list change is visible on the computers page");
        same=base; same.hosts[1].paired=true;
        check(!steamlink::ui_state_equal(base,same),"paired row change is visible on the computers page");
        // The connecting page animates and follows the negotiation.
        base=ready_state();
        base.page=steamlink::UiPage::connecting;
        same=base; same.tick=4;
        check(!steamlink::ui_state_equal(base,same),"the connecting animation redraws");
        same=base; same.session_ready=true;
        check(!steamlink::ui_state_equal(base,same),"negotiation progress redraws the connecting page");
        same=base; same.stream_fps=60;
        check(!steamlink::ui_state_equal(base,same),"the first frame redraws the connecting page");
        same=base; same.queries=9;
        check(steamlink::ui_state_equal(base,same),
            "the discovery counter does not redraw the connecting page");
        // Live audio status belongs to the pages that print it.
        base=ready_state();
        base.page=steamlink::UiPage::advanced;
        same=base; same.audio_active=true; same.audio_fifo_ms=20;
        check(!steamlink::ui_state_equal(base,same),"audio status change is visible on the advanced page");
        base=ready_state();
        base.page=steamlink::UiPage::settings;
        same=base; same.audio_active=true;
        check(!steamlink::ui_state_equal(base,same),"audio status change is visible on settings");
        same=base; same.queries=7;
        check(steamlink::ui_state_equal(base,same),"the discovery counter does not redraw settings");
        // The message page follows its own text only.
        base=ready_state();
        base.page=steamlink::UiPage::message;
        base.message_title="Notice"; base.message_body="text";
        same=base; same.notice="outra";
        check(steamlink::ui_state_equal(base,same),"the home notice does not redraw the message page");
        same=base; same.message_body="updated text";
        check(!steamlink::ui_state_equal(base,same),"message text change is visible");
    }
    std::cout<<"PASS: UI pages, navigation, audio toggle, overlay, honest states, PIN rendering and bounds\n";
}
