#include <cstdio>
#include <cstring>
#include <vector>
#include <orbis/libkernel.h>
#include <orbis/UserService.h>
#include "ui_backend.hpp"
#if defined(__x86_64__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace {
bool read_asset(const char* path,std::vector<std::uint8_t>& bytes,std::size_t size) {
    FILE* file=std::fopen(path,"rb");
    if(!file) return false;
    bytes.resize(size);
    const bool valid=std::fread(bytes.data(),1,size,file)==size && std::fgetc(file)==EOF;
    std::fclose(file);
    return valid;
}
#if defined(__x86_64__) || defined(_M_X64)
// The UI buffers live in cacheable (ONION) memory: the CPU keeps the freshly
// drawn frame in its cache while VideoOut reads system memory. The streaming
// pipeline never shows the problem because it rewrites 8 MB every 16 ms, but a
// menu redraw is followed by the flip within microseconds and the main loop
// then goes idle -- the display kept reading stale lines and the physical 0.39
// runs showed the menu flashing and jagged patches of the previous frame after
// every button press. clflush writes a dirty line back and invalidates it.
void flush_scanout_lines(void* address,std::size_t bytes) {
    if(!address || !bytes) return;
    auto start=reinterpret_cast<std::uintptr_t>(address)&~std::uintptr_t(63);
    const auto end=reinterpret_cast<std::uintptr_t>(address)+bytes;
    for(;start<end;start+=64) _mm_clflush(reinterpret_cast<const void*>(start));
}
void finish_scanout_writeback() { _mm_mfence(); }
#else
void flush_scanout_lines(void*,std::size_t) {}
void finish_scanout_writeback() {}
#endif
void writeback_scanout(void* address,std::size_t bytes) {
    flush_scanout_lines(address,bytes);
    finish_scanout_writeback();
}
constexpr std::size_t ui_frame_bytes=std::size_t(steamlink::ui_width)*steamlink::ui_height*4;
}
bool Ps4Display::initialize(FILE* log) {
    log_=log;
    const std::size_t frame_bytes=ui_frame_bytes;
    if(!read_asset("/app0/assets/images/ui-background.bgra",assets_.background,frame_bytes) ||
       !read_asset("/app0/assets/images/ui-font-alpha.bin",assets_.font,
           std::size_t(steamlink::ui_font_atlas_width)*steamlink::ui_font_atlas_height)) {
        if(log) std::fprintf(log,"UI assets missing or invalid\n");
        return false;
    }
    // One pool: two UI frames followed by the streaming buffers. Each frame
    // starts on a 64 KiB boundary so every VideoOut buffer is aligned.
    constexpr std::size_t slot_alignment=0x10000;
    const std::size_t slot_bytes=(frame_bytes+slot_alignment-1)&~(slot_alignment-1);
    const unsigned total_slots=2+video_buffer_count;
    const std::size_t size=slot_bytes*total_slots;
    video_=sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN,ORBIS_VIDEO_OUT_BUS_MAIN,0,nullptr);
    if(log) std::fprintf(log,"sceVideoOutOpen=%d\n",video_);
    if(video_<0) return false;
    constexpr std::size_t alignment=0x200000;
    // ONION (type 0): cacheable CPU writes. The BGRA scanout path is the one
    // the Moonlight PS4 client uses for its default presentation mode.
    const auto allocate=sceKernelAllocateDirectMemory(0,sceKernelGetDirectMemorySize(),size,alignment,0,&offset_);
    if(log) std::fprintf(log,"UI direct memory allocate=%d bytes=%zu\n",allocate,size);
    if(allocate<0) return false;
    const auto map=sceKernelMapDirectMemory(&memory_,size,0x33,0,offset_,alignment);
    if(log) std::fprintf(log,"UI direct memory map=%d\n",map);
    if(map<0) { sceKernelReleaseDirectMemory(offset_,size); return false; }
    memory_size_=size;
    auto* base=static_cast<unsigned char*>(memory_);
    std::uint32_t* pool[2+video_buffer_count]{};
    for(unsigned i=0;i<2+video_buffer_count;++i)
        pool[i]=reinterpret_cast<std::uint32_t*>(base+slot_bytes*i);
    // UI scanout pool, uncached (WC_GARLIC, type 3). A cacheable buffer is
    // written back lazily: a menu redraw is flipped microseconds after it is
    // drawn and the main loop then idles, so dirty lines can stay in the CPU
    // cache while VideoOut scans the stale content -- the physical 0.39 runs
    // flashed and showed jagged patches of the previous frame after every
    // button press. Uncached memory removes the timing question entirely; the
    // frame is rendered into a cacheable staging buffer and copied once.
    const std::size_t ui_slot_bytes=(frame_bytes+alignment-1)&~(alignment-1);
    const std::size_t ui_pool_bytes=ui_slot_bytes*2;
    off_t ui_offset=0;
    const auto ui_allocate=sceKernelAllocateDirectMemory(0,sceKernelGetDirectMemorySize(),
        ui_pool_bytes,alignment,3,&ui_offset);
    void* ui_memory=nullptr;
    int ui_map_result=-1;
    if(ui_allocate>=0) {
        ui_map_result=sceKernelMapDirectMemory(&ui_memory,ui_pool_bytes,0x33,0,ui_offset,alignment);
        if(ui_map_result<0) { sceKernelReleaseDirectMemory(ui_offset,ui_pool_bytes); ui_memory=nullptr; }
    }
    if(log) std::fprintf(log,"UI scanout wc allocate=%d map=%d bytes=%zu\n",
        ui_allocate,ui_map_result,ui_pool_bytes);
    OrbisVideoOutBufferAttribute attr{};
    sceVideoOutSetBufferAttribute(&attr,0x80000000,1,0,steamlink::ui_width,steamlink::ui_height,steamlink::ui_width);
    std::uint32_t* video_slots[video_buffer_count]{};
    for(unsigned i=0;i<video_buffer_count;++i) video_slots[i]=pool[2+i];
    // All buffers (2 UI + 4 video) register in ONE batch: a second
    // RegisterBuffers call on the same port risks SLOT_OCCUPIED on console.
    const auto register_with=[&](std::uint32_t* ui0,std::uint32_t* ui1) {
        void* list[2+video_buffer_count]{ui0,ui1};
        for(unsigned i=0;i<video_buffer_count;++i) list[2+i]=video_slots[i];
        return sceVideoOutRegisterBuffers(video_,0,list,2+video_buffer_count,&attr);
    };
    int registered=-1;
    if(ui_memory) {
        auto* ui0=static_cast<std::uint32_t*>(ui_memory);
        auto* ui1=reinterpret_cast<std::uint32_t*>(static_cast<unsigned char*>(ui_memory)+ui_slot_bytes);
        registered=register_with(ui0,ui1);
        if(registered>=0) {
            wc_scanout_=true;
            buffers_[0]=ui0;
            buffers_[1]=ui1;
            ui_memory_=ui_memory;
            ui_memory_offset_=ui_offset;
            ui_memory_size_=ui_pool_bytes;
        } else {
            if(log) std::fprintf(log,"UI register buffers (wc scanout)=%d; falling back to onion\n",registered);
            sceKernelMunmap(ui_memory,ui_pool_bytes);
            sceKernelReleaseDirectMemory(ui_offset,ui_pool_bytes);
            ui_memory=nullptr;
        }
    }
    if(registered<0) {
        registered=register_with(pool[0],pool[1]);
        if(registered<0) {
            if(log) std::fprintf(log,"UI register buffers=%d\n",registered);
            sceKernelMunmap(memory_,size);
            sceKernelReleaseDirectMemory(offset_,size);
            return false;
        }
        buffers_[0]=pool[0];
        buffers_[1]=pool[1];
    }
    for(unsigned i=0;i<video_buffer_count;++i) video_buffers_[i]=video_slots[i];
    if(log) std::fprintf(log,"UI register buffers=%d count=%u scanout=%s\n",
        registered,2+video_buffer_count,wc_scanout_?"wc-garlic":"onion+writeback");
    staging_.resize(frame_bytes/4);
    sceVideoOutSetFlipRate(video_,0);
    return true;
}
bool Ps4Display::present(const steamlink::UiState& state) {
    // Full-screen UI can reuse the overlay's staging buffer.
    overlay_cached_=false;
    const auto render_start=sceKernelGetProcessTime();
    const auto pixel_count=std::size_t(steamlink::ui_width)*steamlink::ui_height;
    // Uncached scanout: draw into the cacheable staging frame first, then copy
    // the finished picture into the display buffer (write-combining handles the
    // linear copy efficiently). Cacheable scanout: draw in place and write the
    // dirty lines back before the flip.
    std::uint32_t* target=buffers_[index_];
    if(wc_scanout_) {
        if(staging_.size()!=ui_frame_bytes/4) return false;
        target=staging_.data();
    }
    if(!steamlink::ui_render(target,pixel_count,assets_,state)) return false;
    const auto rendered=sceKernelGetProcessTime();
    if(wc_scanout_)
        std::memcpy(buffers_[index_],staging_.data(),ui_frame_bytes);
    else
        writeback_scanout(buffers_[index_],ui_frame_bytes);
    const auto written_back=sceKernelGetProcessTime();
    if(!flip()) return false;
    last_render_us_=rendered-render_start;
    last_writeback_us_=written_back-rendered;
    last_flip_us_=sceKernelGetProcessTime()-written_back;
    return true;
}
std::uint32_t* Ps4Display::video_buffer(unsigned index) const {
    if(index>=video_buffer_count) return nullptr;
    return video_buffers_[index];
}
bool Ps4Display::render_overlay(unsigned index, const steamlink::UiState& state) {
    if(index>=video_buffer_count || !video_buffers_[index]) return false;
    const auto now=sceKernelGetProcessTime();
    if(!overlay_cached_ || cached_overlay_focus_!=state.overlay_focus ||
       cached_overlay_muted_!=state.mute_overlay_audio || cached_picture_recovery_!=state.picture_recovery ||
       now>=overlay_refresh_us_) {
        steamlink::ui_render_overlay(staging_.data(),staging_.size(),assets_,state);
        overlay_cached_=true;
        cached_overlay_focus_=state.overlay_focus;
        cached_overlay_muted_=state.mute_overlay_audio;
        cached_picture_recovery_=state.picture_recovery;
        overlay_refresh_us_=now+500000;
    }
    // Leave the live picture around the panels untouched, and issue a single
    // cache fence for the overlay rows instead of writing back all 8 MB.
    for(const auto& region:steamlink::ui_overlay_regions) {
        const auto x=steamlink::ui_scale_x(region.x);
        const auto y_end=steamlink::ui_scale_y(region.y+region.height);
        const auto bytes=std::size_t(steamlink::ui_scale_x(region.x+region.width)-x)*sizeof(std::uint32_t);
        for(int y=steamlink::ui_scale_y(region.y);y<y_end;++y) {
            const auto offset=std::size_t(y)*steamlink::ui_width+x;
            auto* row=video_buffers_[index]+offset;
            std::memcpy(row,staging_.data()+offset,bytes);
            flush_scanout_lines(row,bytes);
        }
    }
    finish_scanout_writeback();
    return true;
}
void Ps4Display::render_cursor(unsigned index, int x, int y) {
    if(index>=video_buffer_count || !video_buffers_[index] ||
       x<0 || x>=steamlink::ui_width || y<0 || y>=steamlink::ui_height) return;
    // Fixed-size arrow in output pixels, independent of the host's DPI.
    constexpr char arrow[][14]={
        "#", "##", "#.#", "#..#", "#...#", "#....#", "#.....#", "#......#",
        "#.......#", "#........#", "#.........#", "#..........#", "#......#####",
        "#...#..#", "#..# #..#", "#.#  #..#", "##    #..#", "#     #..#",
        "       ##",
    };
    for(int row=0;row<int(sizeof(arrow)/sizeof(arrow[0])) && y+row<steamlink::ui_height;++row) {
        auto* line=video_buffers_[index]+(y+row)*steamlink::ui_width+x;
        int column=0;
        for(;arrow[row][column] && x+column<steamlink::ui_width;++column) {
            if(arrow[row][column]=='#') line[column]=0xff101010;
            else if(arrow[row][column]=='.') line[column]=0xfff8f8f8;
        }
        writeback_scanout(line,std::size_t(column)*sizeof(*line));
    }
}
bool Ps4Display::present_video_buffer(unsigned index) {
    if(index>=video_buffer_count) return false;
    // Asynchronous presentation: submit the flip and return. VideoOut indices
    // are absolute (the UI owns 0..1, video starts at 2). The main loop keeps
    // polling the pad at ~1 kHz instead of waiting ~14 ms for vsync, and the
    // slot is reported back by take_completed_video_flip() once the flip lands
    // on screen (flips complete in submission order).
    if(pending_flips_>=pending_flip_max_) return false;
    const auto arg=frame_;
    if(sceVideoOutSubmitFlip(video_,int(2+index),ORBIS_VIDEO_OUT_FLIP_VSYNC,arg)<0) return false;
    ++frame_;
    const unsigned tail=(pending_flip_head_+pending_flips_)%pending_flip_max_;
    pending_flip_slot_[tail]=index;
    pending_flip_arg_[tail]=arg;
    ++pending_flips_;
    return true;
}
int Ps4Display::take_completed_video_flip() {
    if(!pending_flips_) return -1;
    OrbisVideoOutFlipStatus status{};
    if(sceVideoOutGetFlipStatus(video_,&status)<0) return -1;
    if(status.flipArg<pending_flip_arg_[pending_flip_head_]) return -1;
    const int slot=int(pending_flip_slot_[pending_flip_head_]);
    pending_flip_head_=(pending_flip_head_+1)%pending_flip_max_;
    --pending_flips_;
    return slot;
}
bool Ps4Display::flip() {
    if(!flip_to(index_)) return false;
    index_=(index_+1)%2;
    return true;
}
bool Ps4Display::wait_flip(std::int64_t arg) {
    const auto submit_time=sceKernelGetProcessTime();
    const auto deadline=submit_time+1000000;
    for(;;) {
        OrbisVideoOutFlipStatus status{};
        if(sceVideoOutGetFlipStatus(video_,&status)<0) return false;
        if(status.flipArg==arg) break;
        if(sceKernelGetProcessTime()>=deadline) return false;
        sceKernelUsleep(1000);
    }
    last_flip_wait_us_=sceKernelGetProcessTime()-submit_time;
    return true;
}
bool Ps4Display::flip_to(unsigned buffer_index) {
    const auto arg=frame_;
    if(sceVideoOutSubmitFlip(video_,int(buffer_index),ORBIS_VIDEO_OUT_FLIP_VSYNC,arg)<0) return false;
    if(!wait_flip(arg)) return false;
    ++frame_;
    return true;
}
bool Ps4Display::dump_frame(const char* path) const {
    FILE* file=std::fopen(path,"wb");
    if(!file) return false;
    const auto* pixels=buffers_[(index_+1)%2];
    const std::size_t size=std::size_t(steamlink::ui_width)*steamlink::ui_height*4;
    const bool ok=std::fwrite(pixels,1,size,file)==size;
    std::fclose(file);
    return ok;
}
// Releases the VideoOut port and both direct-memory pools. Called once from the
// ordered shutdown path in main(): a port left open with flips pending is one
// of the resources the console has to reclaim while it is closing the
// application, which is what it reports as CE-34878-0.
void Ps4Display::shutdown() {
    if(video_<0) return;
    // Let the queued flips land first (bounded: the display engine consumes one
    // per vsync) so nothing is in flight when the port disappears.
    for(unsigned attempt=0;attempt<60 && sceVideoOutIsFlipPending(video_)>0;++attempt)
        sceKernelUsleep(1000);
    if(log_) std::fprintf(log_,"display shutdown: unregistering buffers\n");
    const auto unregistered=sceVideoOutUnregisterBuffers(video_,0);
    if(log_) std::fprintf(log_,"display shutdown: closing port unregister=%d\n",unregistered);
    const auto closed=sceVideoOutClose(video_);
    video_=-1;
    if(log_) std::fprintf(log_,"display shutdown unregister=%d close=%d\n",unregistered,closed);
    // A failed close can leave VideoOut using these scanout buffers.
    if(closed<0 && unregistered<0) return;
    if(memory_) { sceKernelMunmap(memory_,memory_size_); memory_=nullptr; }
    if(offset_) { sceKernelReleaseDirectMemory(offset_,memory_size_); offset_=0; }
    if(ui_memory_) { sceKernelMunmap(ui_memory_,ui_memory_size_); ui_memory_=nullptr; }
    if(ui_memory_offset_) { sceKernelReleaseDirectMemory(ui_memory_offset_,ui_memory_size_); ui_memory_offset_=0; }
    memory_size_=0;
    ui_memory_size_=0;
    buffers_[0]=buffers_[1]=nullptr;
    for(auto*& slot : video_buffers_) slot=nullptr;
    staging_.clear();
    staging_.shrink_to_fit();
}
void Ps4Controller::open_for_user(int user, FILE* log) {
    for (unsigned i = 0; i < max_pads_; ++i)
        if (handles_[i] < 0) {
            handles_[i] = scePadOpen(user, ORBIS_PAD_PORT_TYPE_STANDARD, 0, nullptr);
            if (log) std::fprintf(log, "UI pad open user=%d slot=%u handle=%d\n",
                user, i, handles_[i]);
            return;
        }
}

bool Ps4Controller::initialize(FILE* log) {
    log_ = log;
    OrbisUserServiceInitializeParams parameters{};
    parameters.priority=ORBIS_KERNEL_PRIO_FIFO_LOWEST;
    const auto user_init=sceUserServiceInitialize(&parameters);
    int user=-1;
    const auto user_result=sceUserServiceGetInitialUser(&user);
    const auto pad_init=scePadInit();
    if(log) std::fprintf(log,"UI user initialize=%d get=%d id=%d pad initialize=%d\n",user_init,user_result,user,pad_init);
    if(user_result<0 || pad_init<0) return false;
    user_=user;
    // The foreground user is what AudioOut expects; it is logged next to the
    // login list so a rejected user id can be diagnosed from the log.
    int foreground=-1;
    if(sceUserServiceGetForegroundUser(&foreground)==0) foreground_=foreground;
    open_for_user(user, log);
    // The controller may be assigned to another logged-in user; open every
    // signed-in account and merge their pads.
    OrbisUserServiceLoginUserIdList users{};
    if (sceUserServiceGetLoginUserIdList(&users) == 0) {
        if(log) std::fprintf(log,"UI users initial=%d logged=%d,%d,%d,%d foreground=%d\n",
            user,users.userId[0],users.userId[1],users.userId[2],users.userId[3],foreground_);
        for (const auto id : users.userId)
            if (id >= 0 && id != user) open_for_user(id, log);
    }
    for (const auto handle : handles_)
        if (handle >= 0) return true;
    return false;
}

std::uint32_t Ps4Controller::poll(bool& connected, steamlink::StreamPadState* snapshot,
                                steamlink::TouchContact* touch) {
    if(touch) *touch={};
    connected=false;
    std::uint32_t pressed=0;
    bool snapshot_taken=false;
    const auto now=sceKernelGetProcessTime();
    for (unsigned i = 0; i < max_pads_; ++i) {
        if(handles_[i]<0) continue;
        OrbisPadData data{};
        if(scePadReadState(handles_[i],&data)<0) {
            ++read_failures_;
            if (log_ && read_failures_ <= 3)
                std::fprintf(log_, "UI pad read failed slot=%u\n", i);
            continue;
        }
        connected=connected || data.connected!=0;
        // A pad keeps reporting its last state while disconnected; only the
        // live values are useful.
        const auto buttons=data.connected?data.buttons:0u;
        if ((snapshot || touch) && data.connected && !snapshot_taken) {
            // First connected pad drives the virtual DualShock 4.
            snapshot_taken=true;
            if(touch && data.touch.fingers) {
                const auto& finger=data.touch.touch[0];
                *touch={true,finger.finger,finger.x,finger.y,data.touch.fingers>1};
                if(touch->multiple) {
                    const auto& second=data.touch.touch[1];
                    touch->x=(touch->x+second.x)/2;
                    touch->y=(touch->y+second.y)/2;
                }
            }
            if(snapshot) {
                snapshot->buttons=buttons;
                snapshot->lx=data.leftStick.x;
                snapshot->ly=data.leftStick.y;
                snapshot->rx=data.rightStick.x;
                snapshot->ry=data.rightStick.y;
                snapshot->l2=data.analogButtons.l2;
                snapshot->r2=data.analogButtons.r2;
            }
        }
        if (log_ && buttons != reported_[i]) {
            reported_[i]=buttons;
            std::fprintf(log_, "UI pad state slot=%u buttons=0x%x connected=%d\n",
                i, unsigned(buttons), data.connected?1:0);
        }
        if (buttons != previous_[i]) {
            pressed |= buttons & ~previous_[i];
            previous_[i]=buttons;
        }
    }
    if (connected) last_connected_=now;
    else if (now-last_connected_>=10000000ull) {
        // No pad has reported in ten seconds. The console sign-in state can
        // change after the app starts, so reopen every handle once.
        last_connected_=now;
        if (log_) std::fprintf(log_, "UI pad reopen after idle\n");
        for (auto& handle : handles_)
            if (handle >= 0) { scePadClose(handle); handle = -1; }
        int user=-1;
        if (sceUserServiceGetInitialUser(&user) == 0) open_for_user(user, log_);
        OrbisUserServiceLoginUserIdList users{};
        if (sceUserServiceGetLoginUserIdList(&users) == 0)
            for (const auto id : users.userId)
                if (id >= 0 && id != user) open_for_user(id, log_);
        for (auto& value : previous_) value = 0;
        for (auto& value : reported_) value = 0;
    }
    if (pressed && log_ && !logged_first_input_) {
        logged_first_input_=true;
        std::fprintf(log_, "UI pad first input buttons=0x%x\n", unsigned(pressed));
    }
    return pressed;
}
// Closes every pad handle; called once from the ordered shutdown path.
void Ps4Controller::shutdown() {
    for (auto& handle : handles_) {
        if(handle<0) continue;
        const auto closed=scePadClose(handle);
        if(log_) std::fprintf(log_,"UI pad close handle=%d result=%d\n",handle,closed);
        handle=-1;
    }
}
