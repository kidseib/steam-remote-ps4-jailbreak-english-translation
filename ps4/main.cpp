#include <algorithm>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>
#include <orbis/libkernel.h>
#include <orbis/ImeDialog.h>
#include <orbis/Sysmodule.h>
#include "ui_backend.hpp"
#include "steamlink/build_info.hpp"
#include "native_discovery.hpp"
#include "native_pairing.hpp"
#include "native_streaming.hpp"

namespace {
// Termination request. The console asks the application to quit with SIGTERM
// (Close Application, delete, shutdown, rest mode) and reports CE-34878-0 when
// the process dies as a side effect instead of exiting by itself. The handler
// only records the request (async-signal-safe); the main loop leaves through
// the ordered shutdown at the end of main() and returns 0.
volatile std::sig_atomic_t terminate_requested=0;
int terminate_signal=0;
void on_terminate(int signal_number) {
    terminate_signal=signal_number;
    terminate_requested=1;
}
void install_termination_handlers() {
    std::signal(SIGTERM,on_terminate);
    std::signal(SIGINT,on_terminate);
    std::signal(SIGHUP,on_terminate);
    std::signal(SIGQUIT,on_terminate);
}
void notify(const char* message) {
    OrbisNotificationRequest request{};
    request.type=NotificationRequest; request.targetId=-1;
    std::size_t i=0;
    while(message[i] && i<sizeof(request.message)-1) { request.message[i]=message[i]; ++i; }
    sceKernelSendNotificationRequest(0,&request,sizeof(request),0);
}
[[noreturn]] void idle_after_error(FILE* log,const char* message) {
    notify(message);
    if(log) { std::fprintf(log,"fatal: %s\n",message); std::fflush(log); }
    for(;;) {
        // Even a fatal screen must honour the console's quit request: looping
        // here until the system kills the process is what produced the
        // CE-34878-0 report when the application was closed.
        if(terminate_requested) { std::fflush(nullptr); std::_Exit(0); }
        sceKernelUsleep(100000);
    }
}
constexpr const char* options_path="/data/steamlink-options.txt";
constexpr const char* options_temp_path="/data/steamlink-options.tmp";

void load_options(steamlink::UiState& state) {
    FILE* file=std::fopen(options_path,"r");
    if(!file) return;
    char line[64];
    while(std::fgets(line,sizeof(line),file)) {
        line[std::strcspn(line,"\r\n")]='\0';
        if(std::strcmp(line,"video_preset=0")==0) state.video_preset=steamlink::VideoPreset::wifi_720p;
        else if(std::strcmp(line,"video_preset=1")==0) state.video_preset=steamlink::VideoPreset::full_1080p;
        else if(std::strcmp(line,"video_preset=2")==0) state.video_preset=steamlink::VideoPreset::wifi_1080p;
        else if(std::strcmp(line,"audio=0")==0) state.audio_enabled=false;
        else if(std::strcmp(line,"audio=1")==0) state.audio_enabled=true;
        else if(std::strcmp(line,"mute_overlay_audio=0")==0) state.mute_overlay_audio=false;
        else if(std::strcmp(line,"mute_overlay_audio=1")==0) state.mute_overlay_audio=true;
        else if(std::strcmp(line,"big_picture=0")==0) state.start_in_big_picture=false;
        else if(std::strcmp(line,"big_picture=1")==0) state.start_in_big_picture=true;
        else if(std::strcmp(line,"touchpad_mouse=0")==0) state.touchpad_mouse=0;
        else if(std::strcmp(line,"touchpad_mouse=1")==0) state.touchpad_mouse=45;
        else if(std::strcmp(line,"touchpad_mouse=2")==0) state.touchpad_mouse=85;
        else if(std::strncmp(line,"touchpad_sensitivity=",21)==0) {
            char* end=nullptr;
            const auto value=std::strtoul(line+21,&end,10);
            if(end!=line+21 && *end=='\0' && value<=150) state.touchpad_mouse=unsigned(value);
        } else if(std::strcmp(line,"small_cursor=0")==0) state.small_cursor=false;
        else if(std::strcmp(line,"small_cursor=1")==0) state.small_cursor=true;
    }
    std::fclose(file);
}

steamlink::PcPreferences current_preferences(const steamlink::UiState& state) {
    return {state.start_in_big_picture,state.small_cursor,state.touchpad_mouse,state.video_preset};
}

bool save_options(const steamlink::UiState& state, const steamlink::PcPreferences& settings) {
    FILE* file=std::fopen(options_temp_path,"w");
    if(!file) return false;
    const bool written=std::fprintf(file,"audio=%d\nbig_picture=%d\ntouchpad_sensitivity=%u\nsmall_cursor=%d\nvideo_preset=%u\nmute_overlay_audio=%d\n",
        state.audio_enabled?1:0,settings.start_in_big_picture?1:0,settings.touchpad_mouse,settings.small_cursor?1:0,
        unsigned(settings.video_preset),state.mute_overlay_audio?1:0)>=0;
    const bool closed=std::fclose(file)==0;
    if(written && closed && std::rename(options_temp_path,options_path)==0) return true;
    std::remove(options_temp_path);
    return false;
}
}
int main() {
    install_termination_handlers();
    FILE* log=std::fopen("/data/steamlink-ui.log","w");
    if(log) {
        std::setvbuf(log,nullptr,_IONBF,0);
        std::fprintf(log,"SteamLink PS4 UI " STEAMLINK_BUILD_VERSION " initializing\n"
            "Source revision: " STEAMLINK_SOURCE_REVISION "\n"
            "PS4 title ID: " STEAMLINK_PS4_TITLE_ID "\n");
    }
    Ps4Display display;
    if(!display.initialize(log)) idle_after_error(log,"SteamLink: Could not initialize the display. See /data/steamlink-ui.log.");
    Ps4Controller controller;
    controller.initialize(log);
    steamlink::UiState state;
    NativeDiscovery discovery;
    NativePairing pairing;
    NativeStreaming streaming;
    {
        // The streaming pipeline converts straight into the display buffers.
        constexpr unsigned slot_count=Ps4Display::video_buffer_count;
        std::uint32_t* slots[slot_count]{};
        for(unsigned i=0;i<slot_count;++i) slots[i]=display.video_buffer(i);
        streaming.attach_display_slots(slots,slot_count);
    }
    pairing.load_identity(log,sceKernelGetProcessTime());
    load_options(state);
    auto defaults=current_preferences(state);
    std::string profile_address, profile_hostname;
    const auto apply_pc_preferences=[&]() {
        profile_address=state.address;
        profile_hostname=state.hostname;
        const auto settings=pairing.preferences(state.address,state.hostname,defaults);
        state.start_in_big_picture=settings.start_in_big_picture;
        state.small_cursor=settings.small_cursor;
        state.touchpad_mouse=settings.touchpad_mouse;
        state.video_preset=settings.video_preset;
        state.host_alias=pairing.alias(state.address,state.hostname);
    };
    const auto save_pc_preferences=[&]() {
        if(pairing.matches_host(state.address,state.hostname)) {
            if(pairing.set_preferences(state,log)) return;
        } else {
            const auto settings=current_preferences(state);
            if(save_options(state,settings)) { defaults=settings; return; }
        }
        apply_pc_preferences();
        notify("SteamLink: Could not save settings.");
    };
    const auto show_preferred_pc=[&]() {
        const auto address=pairing.paired_host();
        const auto hostname=pairing.paired_hostname();
        const auto alias=pairing.alias(address,hostname);
        state.preferred_pc_name=!alias.empty()?alias:(!hostname.empty()?hostname:address);
    };
    show_preferred_pc();
    const auto refresh_computers=[&]() {
        std::vector<steamlink::UiHostEntry> hosts;
        for(unsigned i=0;i<discovery.host_count();++i) hosts.push_back(discovery.computer(i));
        pairing.list_computers(hosts);
        steamlink::ui_refresh_computers(state,std::move(hosts));
    };
    refresh_computers();
    // The audio port belongs to the signed-in console user and follows the
    // settings toggle (Raw PCM codec 1 or audio disabled).
    streaming.set_audio_user(controller.user_id());
    streaming.set_audio_codec(state.audio_enabled?1u:0u);
    // Discovery broadcasts with the device id; its socket carries pairing and
    // the streaming session too (the host authorizes by source address).
    discovery.start(state,pairing.device_id());
    // Prefer the PC this console is paired with: more than one Steam machine
    // can answer the broadcast, and a DHCP address change still matches by
    // hostname.
    discovery.set_preferred(pairing.paired_host(),pairing.paired_hostname());
    if(log) std::fprintf(log,"UI render loop started; pages, pairing, audio and session negotiation available\n");
    // Restarts discovery and keeps the paired host preferred: used after a
    // rescan and whenever a session ends (the menu must show live data again).
    const auto restart_discovery=[&]() {
        discovery.start(state,pairing.device_id());
        discovery.set_preferred(pairing.paired_host(),pairing.paired_hostname());
    };
    // Leaves the live session and returns to the home screen with a friendly
    // notice. Pairing/authorization are preserved.
    const auto leave_session=[&](const std::string& notice_text,bool bad) {
        streaming.stop();
        state.session_ready=false;
        state.media_ready=false;
        state.stream_pending=false;
        state.video_started=false;
        state.stream_fps=0;
        state.stream_overlay=false;
        state.stream_retry_available=false;
        state.stream_detail.clear();
        state.page=steamlink::UiPage::home;
        state.focus=0;
        state.notice=notice_text;
        state.notice_bad=bad;
        restart_discovery();
    };
    std::string session_address, session_hostname;
    std::uint16_t session_port = 0;
    std::uint64_t session_host_id = 0;
    const auto connection_failed=[&](std::string detail) {
        leave_session(detail,true);
        state.message_title="Could not connect";
        state.message_body=detail;
        state.stream_retry_available=pairing.matches_host(session_address,session_hostname);
        state.page=steamlink::UiPage::message;
    };
    const auto start_session=[&](bool retry=false) {
        if(retry) {
            // A reconnect targets the previous paired PC, even if another
            // machine answered discovery first. Prefer its current endpoint.
            const auto key=pairing.persistent_key(session_address,session_hostname);
            if(key.empty()) {
                connection_failed("This PC needs to be paired again.");
                return;
            }
            steamlink::UiHostEntry match;
            unsigned matches=0;
            for(unsigned i=0;i<discovery.host_count();++i) {
                const auto pc=discovery.computer(i);
                if(!pc.streaming || pairing.persistent_key(pc.address,pc.hostname)!=key) continue;
                match=pc;
                if(pc.address==session_address && pc.hostname==session_hostname) { matches=1; break; }
                ++matches;
            }
            if(matches==1 && discovery.select_host(match,state)) {
                session_address=state.address;
                session_hostname=state.hostname;
                session_port=state.host_port;
                session_host_id=discovery.host_client_id();
            } else {
                state.address=session_address;
                state.hostname=session_hostname;
                state.host_port=session_port;
            }
        } else {
            session_address=state.address;
            session_hostname=state.hostname;
            session_port=state.host_port;
            session_host_id=discovery.host_client_id();
        }
        apply_pc_preferences();
        state.session_ready=false;
        state.media_ready=false;
        state.video_started=false;
        state.stream_overlay=false;
        state.picture_recovery=steamlink::PictureRecovery::idle;
        state.stream_retry_available=false;
        state.stream_detail.clear();
        state.notice.clear();
        state.stream_fps=0;
        state.page=steamlink::UiPage::connecting;
        const auto key=pairing.persistent_key(session_address,session_hostname);
        const int reuse_socket=retry?-1:pairing.take_socket();
        if(!streaming.start(log,state,session_address,session_port,key,
                pairing.device_id(),session_host_id,reuse_socket>=0?pairing.request_id():0,
                sceKernelGetProcessTime(),reuse_socket)) {
            connection_failed(state.stream_detail.empty()?"Could not start streaming.":state.stream_detail);
        }
    };
    auto next_heartbeat=sceKernelGetProcessTime()+1000000;
    auto next_ui_heartbeat=sceKernelGetProcessTime()+5000000;
    auto next_animation=sceKernelGetProcessTime()+120000;
    std::uint64_t fps_window_frames=0,fps_window_start=sceKernelGetProcessTime(),next_fps_window=fps_window_start+1000000;
    bool dump_attempted=false;
    unsigned frame=0;
    unsigned pin_attempts=0;
    steamlink::PairStatus last_pair_status=steamlink::PairStatus::idle;
    bool last_session_ready=false;
    bool diagnostic_autoplay=false;
    if(FILE* marker=std::fopen("/data/steamlink-autoplay.txt","r")) { diagnostic_autoplay=true; std::fclose(marker); }
    // Diagnostic: /data/steamlink-overlay.txt starts the session with the local
    // overlay already open (validates the overlay over live video).
    bool diagnostic_overlay=false;
    if(FILE* marker=std::fopen("/data/steamlink-overlay.txt","r")) { diagnostic_overlay=true; std::fclose(marker); }
    bool diagnostic_autoplay_started=false;
    // The console menu redraws only when something the renderer reads changed.
    // Flipping the two UI buffers every loop made the static screen flicker.
    steamlink::UiState rendered_state;
    bool rendered_once=false;
    std::uint64_t present_frames=0;
    std::uint64_t ui_flips=0;
    unsigned present_rejected=0;
    unsigned ui_present_failures=0;
    std::uint64_t quit_chord_start=0;
    steamlink::TouchpadMouse touchpad;
    steamlink::UiNavigationRepeat navigation;
    bool recovery_screen = false;
    bool renaming = false, ime_owned = false;
    steamlink::UiHostEntry rename_host;
    constexpr unsigned name_length = 24;
    wchar_t rename_text[name_length+1]{};
    std::uint64_t computer_refresh_at = 0;
    std::uint64_t recovery_screen_refresh_us = 0;
    for(;;) {
        // The console asked the application to quit: leave the loop so the
        // ordered shutdown below runs and main() returns 0.
        if(terminate_requested) break;
        steamlink::StreamPadState pad_state{};
        steamlink::TouchContact contact;
        const auto pad_pressed=controller.poll(state.controller_connected,&pad_state,&contact);
        const auto input_now=sceKernelGetProcessTime();
        const bool local_menu=state.page!=steamlink::UiPage::streaming || state.stream_overlay;
        const auto pressed=navigation.update(pad_pressed,pad_state.buttons,
            pad_state.lx,pad_state.ly,local_menu && state.controller_connected,input_now);
        // While the local overlay is open the game receives a neutral pad, so
        // navigating the menu never reaches it. Otherwise the full pad state is
        // forwarded (NativeStreaming only transmits changes).
        if(state.page==steamlink::UiPage::streaming && state.stream_overlay) {
            steamlink::StreamPadState neutral{};
            neutral.lx=neutral.ly=neutral.rx=neutral.ry=128;
            streaming.set_pad_state(neutral);
        } else {
            streaming.set_pad_state(pad_state);
        }
        auto action=steamlink::UiAction::none;
        if(renaming) {
            if(sceImeDialogGetStatus()==ORBIS_DIALOG_STATUS_STOPPED) {
                OrbisDialogResult result{};
                if(sceImeDialogGetResult(&result)==0 && result.endstatus==ORBIS_DIALOG_OK) {
                    std::string alias;
                    for(unsigned i=0;i<name_length && rename_text[i];++i) {
                        const auto ch=rename_text[i];
                        if(ch>=L' ' && ch<=L'~') alias.push_back(static_cast<char>(ch));
                    }
                    while(!alias.empty() && alias.back()==' ') alias.pop_back();
                    if(!pairing.set_alias(rename_host,alias,log))
                        notify("SteamLink: Could not save PC name.");
                    state.host_alias=pairing.alias(state.address,state.hostname);
                    show_preferred_pc();
                    refresh_computers();
                }
                sceImeDialogTerm();
                renaming=false;
            }
        } else {
            action=steamlink::ui_input(state,pressed);
        }
        const bool mouse_enabled=state.page==steamlink::UiPage::streaming &&
            !state.stream_overlay && state.touchpad_mouse!=0;
        const auto motion=touchpad.update(contact,input_now,mouse_enabled,
            (pad_state.buttons&0x100000u)!=0,int(state.touchpad_mouse));
        streaming.update_mouse(log,motion,mouse_enabled,input_now);
        switch(action) {
        case steamlink::UiAction::rescan:
            restart_discovery();
            dump_attempted=false;
            if(log) std::fprintf(log,"UI rescan requested\n");
            break;
        case steamlink::UiAction::host_next:
            discovery.select_next(state);
            state.paired=pairing.matches_host(state.address,state.hostname);
            if(log) std::fprintf(log,"UI host selection=%u/%u host=%s address=%s paired=%d\n",
                discovery.host_index()+1,discovery.host_count(),state.hostname.c_str(),
                state.address.c_str(),state.paired?1:0);
            break;
        case steamlink::UiAction::host_select: {
            if(state.focus>=state.hosts.size()) break;
            const auto& host=state.hosts[state.focus];
            if(!host.online || !discovery.select_host(host,state)) {
                notify("SteamLink: PC offline. Start Steam and wait for it to appear.");
                break;
            }
            if(!host.streaming) {
                notify("SteamLink: Enable Remote Play in Steam on this PC.");
                break;
            }
            state.paired=pairing.matches_host(state.address,state.hostname);
            apply_pc_preferences();
            state.focus=0;
            if(state.paired) {
                start_session();
            } else {
                ++pin_attempts;
                state.page=steamlink::UiPage::pairing;
                if(!pairing.start(log,state,state.address,state.host_port,
                        sceKernelGetProcessTime()+pin_attempts,discovery.take_socket()))
                    notify("SteamLink: Could not start pairing.");
            }
            break;
        }
        case steamlink::UiAction::host_favorite: {
            if(state.focus>=state.hosts.size()) break;
            const auto host=state.hosts[state.focus];
            if(!pairing.toggle_favorite(host,log)) notify("SteamLink: Could not save favorite.");
            refresh_computers();
            break;
        }
        case steamlink::UiAction::host_rename: {
            if(state.focus>=state.hosts.size()) break;
            rename_host=state.hosts[state.focus];
            const auto module=ORBIS_SYSMODULE_IME_DIALOG;
            if(sceSysmoduleIsLoaded(module)!=0) ime_owned=sceSysmoduleLoadModule(module)==0;
            const auto name=rename_host.alias.empty()?rename_host.hostname:rename_host.alias;
            std::fill_n(rename_text,name_length+1,L'\0');
            for(unsigned i=0;i<name_length && i<name.size();++i)
                rename_text[i]=static_cast<unsigned char>(name[i]);
            OrbisImeDialogSetting settings{};
            settings.userId=controller.foreground_user_id()>=0?controller.foreground_user_id():controller.user_id();
            settings.type=ORBIS_TYPE_BASIC_LATIN;
            settings.maxTextLength=name_length;
            settings.inputTextBuffer=rename_text;
            settings.horizontalAlignment=ORBIS_H_CENTER;
            settings.verticalAlignment=ORBIS_V_CENTER;
            settings.posx=960;
            settings.posy=540;
            settings.title=L"PC name";
            renaming=(ime_owned || sceSysmoduleIsLoaded(module)==0) && sceImeDialogInit(&settings,nullptr)==0;
            if(!renaming) notify("SteamLink: Could not open the keyboard.");
            break;
        }
        case steamlink::UiAction::net_test:
            discovery.start_network_test(state);
            if(log) std::fprintf(log,"UI network test requested host=%s\n",state.hostname.c_str());
            break;
        case steamlink::UiAction::big_picture_toggle:
            state.start_in_big_picture=!state.start_in_big_picture;
            save_pc_preferences();
            break;
        case steamlink::UiAction::touchpad_mouse_cycle:
            state.touchpad_mouse=state.touchpad_mouse?0:45;
            save_pc_preferences();
            break;
        case steamlink::UiAction::touchpad_slower:
            state.touchpad_mouse=state.touchpad_mouse>10?state.touchpad_mouse-10:0;
            save_pc_preferences();
            break;
        case steamlink::UiAction::touchpad_faster:
            state.touchpad_mouse=state.touchpad_mouse<140?state.touchpad_mouse+10:150;
            save_pc_preferences();
            break;
        case steamlink::UiAction::video_preset_changed:
            save_pc_preferences();
            break;
        case steamlink::UiAction::cursor_size_toggle:
            state.small_cursor=!state.small_cursor;
            save_pc_preferences();
            break;
        case steamlink::UiAction::audio_toggle:
            state.audio_enabled=!state.audio_enabled;
            streaming.set_audio_codec(state.audio_enabled?1u:0u);
            if(!save_options(state,defaults)) notify("SteamLink: Could not save settings.");
            notify(state.audio_enabled?"SteamLink: Audio enabled (48 kHz PCM).":"SteamLink: Audio disabled.");
            if(log) std::fprintf(log,"UI audio toggled enabled=%d\n",state.audio_enabled?1:0);
            break;
        case steamlink::UiAction::pair:
            ++pin_attempts;
            if(!pairing.start(log,state,state.address,state.host_port,
                    sceKernelGetProcessTime()+pin_attempts,discovery.take_socket())) {
                notify("SteamLink: Could not start pairing.");
            }
            break;
        case steamlink::UiAction::pair_cancel:
            pairing.stop();
            restart_discovery();
            state.pair_status=steamlink::PairStatus::idle;
            state.pair_detail.clear();
            if(log) std::fprintf(log,"UI pairing canceled\n");
            break;
        case steamlink::UiAction::pair_resend:
            pairing.resend(log,state);
            break;
        case steamlink::UiAction::play:
            start_session();
            break;
        case steamlink::UiAction::play_retry:
        case steamlink::UiAction::stream_reconnect:
            start_session(true);
            break;
        case steamlink::UiAction::play_cancel:
            streaming.stop();
            state.stream_pending=false;
            state.session_ready=false;
            state.video_started=false;
            state.stream_detail.clear();
            state.page=steamlink::UiPage::home;
            state.focus=0;
            state.notice="Streaming canceled.";
            state.notice_bad=false;
            restart_discovery();
            if(log) std::fprintf(log,"UI streaming canceled\n");
            break;
        case steamlink::UiAction::stream_end:
            notify("SteamLink: Streaming ended.");
            leave_session("Streaming ended.",false);
            if(log) std::fprintf(log,"UI streaming ended from the overlay\n");
            break;
        case steamlink::UiAction::overlay_audio_toggle:
            state.mute_overlay_audio=!state.mute_overlay_audio;
            if(!save_options(state,defaults)) {
                state.mute_overlay_audio=!state.mute_overlay_audio;
                notify("SteamLink: Could not save menu audio setting.");
            }
            break;
        case steamlink::UiAction::recover_picture:
            streaming.request_picture_recovery();
            break;
        case steamlink::UiAction::guide_pulse:
            streaming.request_guide_pulse();
            if(log) std::fprintf(log,"UI guide pulse requested (back to Steam)\n");
            break;
        default:
            break;
        }
        if(pressed && log) std::fprintf(log,"UI input=0x%x page=%d focus=%u overlay=%d\n",
            unsigned(pressed),int(state.page),state.focus,state.stream_overlay?1:0);
        if(state.page!=steamlink::UiPage::pairing && state.page!=steamlink::UiPage::connecting &&
            state.page!=steamlink::UiPage::streaming) discovery.tick(state);
        if(state.page!=steamlink::UiPage::streaming && state.page!=steamlink::UiPage::connecting &&
           (state.address!=profile_address || state.hostname!=profile_hostname)) apply_pc_preferences();
        if(state.page!=steamlink::UiPage::computers) computer_refresh_at=0;
        if(state.page==steamlink::UiPage::computers && input_now>=computer_refresh_at) {
            refresh_computers();
            computer_refresh_at=input_now+125000;
        }
        state.paired=pairing.matches_host(state.address,state.hostname);
        pairing.tick(log,state);
        if(diagnostic_autoplay && !diagnostic_autoplay_started && state.paired && state.host_found) {
            diagnostic_autoplay_started=true;
            if(log) std::fprintf(log,"diagnostic autoplay starting authorized session\n");
            start_session();
        }
        streaming.set_audio_muted(state.page==steamlink::UiPage::streaming &&
            state.stream_overlay && state.mute_overlay_audio);
        streaming.tick(log,state);
        // The host ended the stream (StopVideoData without a restart, or the
        // media connection went silent): back to the home screen, pairing kept.
        if(streaming.take_remote_ended()) {
            const auto detail=streaming.remote_end_detail();
            if(streaming.remote_disconnected()) connection_failed(detail);
            else leave_session(detail.empty()?"The PC ended the stream.":detail,false);
            if(log) std::fprintf(log,"UI returned home: %s\n",detail.c_str());
        }
        // The local menu must never compete with the live video for the
        // display. The connecting page is the one menu that coexists with the
        // pipeline (frames are held until the page switches).
        if(streaming.running() && state.page!=steamlink::UiPage::streaming &&
           state.page!=steamlink::UiPage::connecting) {
            streaming.stop();
            state.session_ready=false;
            state.stream_pending=false;
            state.video_started=false;
            state.stream_detail.clear();
            state.page=steamlink::UiPage::home;
            state.notice="Streaming ended.";
            state.notice_bad=false;
            restart_discovery();
            if(log) std::fprintf(log,"UI stream stopped: page left streaming while running\n");
        }
        if(streaming.take_unauthorized()) {
            if(pairing.clear_authorization(session_address,session_hostname,log)) {
                show_preferred_pc();
                state.paired=false;
                notify("SteamLink: Authorization expired. Press X to pair again.");
                leave_session("Authorization expired. Press X to pair again.",true);
            } else {
                // The rejection came from a host this console never paired
                // with: keep the stored key and let the user pair explicitly.
                notify("SteamLink: This PC does not recognize the console. Pair again.");
                leave_session("This PC is unauthorized. Press X to pair.",true);
                if(log) std::fprintf(log,
                    "streaming unauthorized for non-paired host=%s hostname=%s; pairing kept\n",
                    state.address.c_str(),state.hostname.c_str());
            }
        }
        steamlink::Bytes rotated;
        if(streaming.take_rotated_key(rotated)) pairing.update_persistent_key(session_address,session_hostname,rotated,log);
        if(state.pair_status!=last_pair_status) {
            last_pair_status=state.pair_status;
            if(state.pair_status==steamlink::PairStatus::success) {
                notify("SteamLink: PS4 paired. Starting the stream...");
                // The official client sends the streaming request right after
                // the pairing confirmation; the host expects it promptly.
                state.paired=true;
                start_session();
            } else if(state.pair_status==steamlink::PairStatus::failed) {
                notify("SteamLink: Pairing failed. See /data/steamlink-ui.log");
            } else if(state.pair_status==steamlink::PairStatus::timeout) {
                notify("SteamLink: The PC did not respond to the pairing request.");
            }
        }
        // Session -> connecting -> streaming transitions.
        state.media_ready=streaming.media_ready();
        state.video_started=streaming.video_started();
        state.audio_active=streaming.audio_active();
        state.audio_fifo_ms=streaming.audio_fifo_ms();
        state.audio_underflows=unsigned(streaming.audio_underflows());
        state.audio_packets=streaming.audio_packets();
        state.net_test=discovery.net_test_state();
        state.net_test_ms=discovery.net_test_ms();
        state.selected_host=discovery.host_index();
        state.input_latency_ms=unsigned(streaming.input_latency_average()/1000);
        state.present_latency_ms=unsigned(streaming.video_present_age_average()/1000);
        state.video_queue=streaming.video_queue_depth();
        if(streaming.running()) {
            if(state.page==steamlink::UiPage::connecting && streaming.frames_published()>0) {
                state.page=steamlink::UiPage::streaming;
                pairing.remember_host(session_address,session_hostname,log);
                show_preferred_pc();
                if(diagnostic_overlay) {
                    state.stream_overlay=true;
                    state.overlay_focus=0;
                }
                if(log) std::fprintf(log,"UI first frame presented; entering the streaming page\n");
            }
        } else if(state.page==steamlink::UiPage::connecting || state.page==steamlink::UiPage::streaming) {
            connection_failed(state.stream_detail.empty()?"Steam did not start streaming.":state.stream_detail);
            if(log) std::fprintf(log,"UI session ended before video started\n");
        }
        if(state.session_ready!=last_session_ready) {
            last_session_ready=state.session_ready;
            if(state.session_ready) notify("SteamLink: The PC is now streaming.");
        }
        bool presented_now=false;
        unsigned video_slot=0;
        if(state.page==steamlink::UiPage::streaming && streaming.take_video_slot(video_slot)) {
            // Local overlay first: it is drawn over the converted frame, so the
            // picture never has to be copied or re-rendered.
            if(state.stream_overlay) display.render_overlay(video_slot,state);
            else if(state.small_cursor && streaming.cursor().visible) {
                const auto& cursor=streaming.cursor();
                display.render_cursor(video_slot,int(cursor.x*(steamlink::ui_width-1)),
                    int(cursor.y*(steamlink::ui_height-1)));
            }
            // Asynchronous flip: submit and return. Blocking on vsync here cost
            // ~14 ms per frame and capped the Remote HID reports at ~83 Hz,
            // which is the input delay the 1080p physical test reported.
            if(!display.present_video_buffer(video_slot)) {
                // Submit rejected (VideoOut queue full after a stall): drop the
                // frame, keep the previous picture and return the slot to the
                // converter. This must not be fatal.
                streaming.drop_video_slot(video_slot);
                ++present_rejected;
                if(log && present_rejected<=5)
                    std::fprintf(log,"UI present submit rejected slot=%u count=%u\n",
                        video_slot,present_rejected);
            } else {
                recovery_screen=false;
                ++present_frames;
                presented_now=true;
                if(log && present_frames<=8)
                    std::fprintf(log,"UI present slot=%u submitted frames=%llu\n",
                        video_slot,static_cast<unsigned long long>(present_frames));
            }
        }
        // Flips complete in submission order: release each slot as its flip
        // lands on screen so the converter always has buffers, and the main
        // loop never waits for vsync.
        for(int done=display.take_completed_video_flip();done>=0;done=display.take_completed_video_flip())
            streaming.release_video_slot(unsigned(done));
        if(!presented_now) {
            if(state.page!=steamlink::UiPage::streaming || !streaming.running()) {
                recovery_screen=false;
                // Menu pages: render only when the state changed. The last
                // flipped buffer stays on screen untouched.
                if(!rendered_once || !steamlink::ui_state_equal(rendered_state,state)) {
                    if(display.present(state)) {
                        rendered_state=state;
                        rendered_once=true;
                        ++ui_flips;
                        ui_present_failures=0;
                    } else {
                        // A rejected flip (VideoOut queue momentarily full) must
                        // not kill the menu: the rendered state stays unequal so
                        // the next iteration retries. Only a persistent failure
                        // is fatal.
                        ++ui_present_failures;
                        if(log && ui_present_failures<=5)
                            std::fprintf(log,"UI present failed count=%u\n",ui_present_failures);
                        if(ui_present_failures>=120)
                            idle_after_error(log,"SteamLink: Could not present the screen. See /data/steamlink-ui.log.");
                    }
                } else {
                    sceKernelUsleep(4000);
                }
            } else if((state.stream_overlay && state.picture_age_ms>=250) || recovery_screen) {
                // Video may be frozen. Use the independent UI buffers so the
                // overlay is usable even when no new video buffer arrives.
                const bool redraw=!recovery_screen || rendered_state.stream_overlay!=state.stream_overlay
                    || rendered_state.overlay_focus!=state.overlay_focus
                    || rendered_state.mute_overlay_audio!=state.mute_overlay_audio
                    || rendered_state.picture_recovery!=state.picture_recovery || (state.stream_overlay && input_now>=recovery_screen_refresh_us);
                if(redraw && display.present(state)) {
                    recovery_screen=true;
                    rendered_state=state;
                    recovery_screen_refresh_us=input_now+500000;
                } else {
                    sceKernelUsleep(4000);
                }
            } else {
                // Stream page with no new frame: the last flipped buffer stays
                // on screen; wait briefly for the converter.
                sceKernelUsleep(1000);
            }
        }
        // Exit chord: Options + Touchpad held for ~1 s. The pad is read
        // locally, so it works even when Remote HID is not yet streaming.
        constexpr std::uint32_t chord_options=0x0008u, chord_touchpad=0x100000u;
        if(state.page==steamlink::UiPage::streaming &&
           (pad_state.buttons&(chord_options|chord_touchpad))==(chord_options|chord_touchpad)) {
            const auto now=sceKernelGetProcessTime();
            if(!quit_chord_start) quit_chord_start=now;
            else if(now-quit_chord_start>=900000ull) {
                quit_chord_start=0;
                notify("SteamLink: Streaming ended.");
                leave_session("Streaming ended.",false);
                if(log) std::fprintf(log,"UI streaming canceled by pad chord\n");
            }
        } else {
            quit_chord_start=0;
        }
        ++frame;
        const auto now=sceKernelGetProcessTime();
        // Animate only the pages that actually show movement, and slowly: the
        // console redraws the whole 1080p frame per flip, so re-rendering the
        // home screen (or any static page) while discovery runs would make the
        // picture strobe instead of animating a single indicator.
        const bool animating=(state.page==steamlink::UiPage::computers &&
                (state.searching || state.net_test==steamlink::NetTestState::running)) ||
            state.page==steamlink::UiPage::connecting ||
            state.pair_status==steamlink::PairStatus::in_progress;
        if(animating && now>=next_animation) {
            next_animation=now+200000;
            ++state.tick;
        }
        if(now>=next_fps_window) {
            const auto frames=streaming.frames_published();
            const auto elapsed=now-fps_window_start;
            state.stream_fps=elapsed?unsigned((frames-fps_window_frames)*1000000ull/elapsed):0;
            fps_window_frames=frames;
            fps_window_start=now;
            next_fps_window=now+1000000;
        }
        if(!state.searching && !dump_attempted && frame>30) {
            const bool saved=display.dump_frame("/data/steamlink-ui-frame.bgra");
            dump_attempted=true;
            if(log) std::fprintf(log,"UI framebuffer dump=%d frames=%u\n",saved,frame);
        }
        if(!state.searching && now>=next_heartbeat) {
            discovery.heartbeat(); next_heartbeat=now+1000000;
        }
        if(log && now>=next_ui_heartbeat) {
            next_ui_heartbeat=now+5000000;
            std::fprintf(log,
                "UI heartbeat t=%us frames=%u page=%d tick=%u video=%llu fps=%u audio=%d fifo=%ums underflows=%llu packets=%llu "
                "ui_flips=%llu video_flips=%llu ui_render=%lluus ui_writeback=%lluus ui_flip=%lluus "
                "present_age_avg=%lluus input_avg=%lluus rejected=%u net=%ums "
                "ctrl_acks=%llu ctrl_nacks=%llu ctrl_retx=%llu ctrl_win=%u ctrl_reconnect=%llu\n",
                unsigned(now/1000000ull),frame,int(state.page),state.tick,
                static_cast<unsigned long long>(streaming.frames_published()),
                state.stream_fps,state.audio_active?1:0,state.audio_fifo_ms,
                static_cast<unsigned long long>(state.audio_underflows),
                static_cast<unsigned long long>(state.audio_packets),
                static_cast<unsigned long long>(ui_flips),
                static_cast<unsigned long long>(present_frames),
                static_cast<unsigned long long>(display.last_render_us()),
                static_cast<unsigned long long>(display.last_writeback_us()),
                static_cast<unsigned long long>(display.last_flip_us()),
                static_cast<unsigned long long>(streaming.video_present_age_average()),
                static_cast<unsigned long long>(streaming.input_latency_average()),
                present_rejected,state.net_test_ms,
                static_cast<unsigned long long>(streaming.control_acks()),
                static_cast<unsigned long long>(streaming.control_nacks()),
                static_cast<unsigned long long>(streaming.control_retransmits()),
                streaming.control_in_flight(),
                static_cast<unsigned long long>(streaming.control_reconnects()));
        }
        // With the asynchronous flip the loop is no longer paced by vsync, so
        // it idles briefly to keep the pad poll (and the HID reports) at ~1 kHz
        // without spinning the CPU the decoder needs.
        sceKernelUsleep(presented_now?500:1000);
    }
    // Ordered shutdown. The console reports CE-34878-0 when the application is
    // torn down with threads still blocked in AudioOut/VideoOut/network calls,
    // so every thread this app created is joined and every port is released
    // before main() returns 0. The markers below are the evidence for the next
    // physical run: if the log stops before "shutdown complete" the console
    // killed the process instead of asking for a clean exit.
    if(log) std::fprintf(log,"shutdown requested signal=%d frames=%u\n",terminate_signal,frame);
    if(renaming) sceImeDialogTerm();
    streaming.stop(false);
    if(log) std::fprintf(log,"shutdown streaming complete\n");
    pairing.stop();
    discovery.shutdown();
    if(log) std::fprintf(log,"shutdown discovery complete\n");
    controller.shutdown();
    if(ime_owned) sceSysmoduleUnloadModule(ORBIS_SYSMODULE_IME_DIALOG);
    if(log) std::fprintf(log,"shutdown controller complete\n");
    display.shutdown();
    if(log) {
        std::fprintf(log,"shutdown display complete\n");
        std::fprintf(log,"shutdown complete\n");
        std::fclose(log);
        log=nullptr;
    }
    return 0;
}
