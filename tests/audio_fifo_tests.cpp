#include "steamlink/audio_fifo.hpp"
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

static void check(bool condition,const char* message) {
    if(!condition) { std::cerr<<"FAIL: "<<message<<'\n'; std::exit(1); }
}
static std::vector<std::uint8_t> pcm16(const std::vector<std::int16_t>& samples) {
    std::vector<std::uint8_t> bytes(samples.size()*2);
    for(std::size_t i=0;i<samples.size();++i) {
        const auto value=static_cast<std::uint16_t>(samples[i]);
        bytes[i*2]=static_cast<std::uint8_t>(value&0xffu);
        bytes[i*2+1]=static_cast<std::uint8_t>(value>>8);
    }
    return bytes;
}
int main() {
    // Round trip: 48 kHz stereo frames come out exactly as they went in.
    {
        steamlink::AudioFifo fifo(256);
        check(fifo.capacity()==256,"requested capacity kept");
        std::vector<std::int16_t> input;
        for(unsigned i=0;i<100;++i) { input.push_back(std::int16_t(i)); input.push_back(std::int16_t(-int(i))); }
        const auto bytes=pcm16(input);
        check(fifo.push(bytes.data(),bytes.size(),2,48000)==100,"all frames appended");
        check(fifo.available()==100,"available frames counted");
        std::vector<std::int16_t> block(40*2,0);
        check(fifo.pop(block.data(),40),"pop fills a full block");
        check(std::memcmp(block.data(),input.data(),40*2*2)==0,"samples are byte exact");
        check(fifo.available()==60,"read pointer advanced");
        std::vector<std::int16_t> remainder(60*2,0);
        check(fifo.pop(remainder.data(),60),"pop fills the remaining block");
        check(remainder[0]==40 && remainder[1]==-40 && remainder[118]==99 && remainder[119]==-99,
            "remaining frames continue where the first block ended");
        check(fifo.available()==0,"fifo drained");
        check(!fifo.pop(block.data(),1),"empty fifo refuses a block (underflow)");
        check(fifo.milliseconds()==0,"empty fifo reports zero milliseconds");
    }
    // Partial pushes: a frame split across two pushes stays pending (the media
    // thread may hand over a buffer ending mid-frame).
    {
        steamlink::AudioFifo fifo(128);
        const auto bytes=pcm16({10,20,30,40});
        check(fifo.push(bytes.data(),3,2,48000)==0,"a partial frame alone appends nothing");
        check(fifo.available()==0,"no complete frame buffered");
        check(fifo.push(bytes.data(),bytes.size(),2,48000)==2,"complete frames appended");
        std::vector<std::int16_t> block(2*2,0);
        check(fifo.pop(block.data(),2) && block[0]==10 && block[1]==20 && block[2]==30 && block[3]==40,
            "complete frames intact");
    }
    // Overrun: the oldest frames are dropped and counted, the newest survive.
    {
        steamlink::AudioFifo fifo(128);
        std::vector<std::int16_t> input;
        for(unsigned i=0;i<300;++i) { input.push_back(std::int16_t(i)); input.push_back(std::int16_t(i)); }
        const auto bytes=pcm16(input);
        check(fifo.push(bytes.data(),bytes.size(),2,48000)==300,"overrun still appends");
        check(fifo.available()<=fifo.capacity()-1,"fifo never exceeds capacity");
        check(fifo.overruns()>0,"overrun counted");
        // The newest frames are the ones kept: the last sample written is 299.
        std::vector<std::int16_t> tail(fifo.available()*2,0);
        check(fifo.pop(tail.data(),fifo.available()),"pop the surviving frames");
        check(tail[tail.size()-2]==299 && tail[tail.size()-1]==299,"newest audio survives an overrun");
    }
    // Mono is duplicated to stereo and non-48k rates are resampled.
    {
        steamlink::AudioFifo fifo(1024);
        const auto mono=pcm16({1000,2000,3000});
        check(fifo.push(mono.data(),mono.size(),1,48000)==3,"mono frames appended");
        std::vector<std::int16_t> block(3*2,0);
        check(fifo.pop(block.data(),3),"mono pop");
        check(block[0]==1000 && block[1]==1000 && block[4]==3000 && block[5]==3000,
            "mono duplicated into both channels");
        fifo.reset();
        // 24 kHz -> 48 kHz doubles the frame count.
        std::vector<std::int16_t> input;
        for(unsigned i=0;i<240;++i) { input.push_back(std::int16_t(i)); input.push_back(std::int16_t(i)); }
        const auto bytes=pcm16(input);
        const auto appended=fifo.push(bytes.data(),bytes.size(),2,24000);
        check(appended>=479 && appended<=481,"24 kHz resampled to 48 kHz (1:2)");
        // 96 kHz -> 48 kHz halves it.
        fifo.reset();
        check(fifo.push(bytes.data(),bytes.size(),2,96000)>=119 &&
              fifo.push(bytes.data(),0,2,96000)==0,"96 kHz resampled to 48 kHz (2:1)");
        // Six-channel input keeps the first two channels.
        fifo.reset();
        std::vector<std::int16_t> six;
        for(unsigned i=0;i<50;++i)
            six.insert(six.end(),{std::int16_t(100+i),std::int16_t(200+i),7,8,9,10});
        const auto six_bytes=pcm16(six);
        check(fifo.push(six_bytes.data(),six_bytes.size(),6,48000)==50,"six channels accepted");
        std::vector<std::int16_t> first(2,0);
        check(fifo.pop(first.data(),1) && first[0]==100 && first[1]==200,
            "first two channels kept, extras dropped");
    }
    // Reset clears the buffer, the resampler phase and the counters survive as
    // evidence for the session log.
    {
        steamlink::AudioFifo fifo(128);
        const auto bytes=pcm16({1,2,3,4,5,6});
        fifo.push(bytes.data(),bytes.size(),2,48000);
        fifo.count_underflow();
        fifo.reset();
        check(fifo.available()==0,"reset empties the fifo");
        check(fifo.underflows()==1,"underflow counter kept for the log");
    }
    // Latency trim: the consumer drops the oldest frames back to the target so
    // a burst (the first PCM packet of a session held ~98 ms) does not become
    // permanent delay. Only the consumer calls it, so the newest audio survives.
    {
        steamlink::AudioFifo fifo(4096);
        std::vector<std::int16_t> input;
        for(unsigned i=0;i<4095;++i) { input.push_back(std::int16_t(i&0x7fff)); input.push_back(std::int16_t(i&0x7fff)); }
        const auto bytes=pcm16(input);
        check(fifo.push(bytes.data(),bytes.size(),2,48000)>=4094,"burst appended");
        check(fifo.milliseconds()>=80,"burst fills the fifo");
        const auto dropped=fifo.trim(1024);
        check(dropped>=2000,"trim drops the oldest frames");
        check(fifo.available()==1024,"trim lands on the target");
        check(fifo.milliseconds()>=21 && fifo.milliseconds()<=22,"target is about 21 ms");
        // The surviving frames are the newest ones: the last frame written was
        // 4094, and it must still be the last one popped.
        std::vector<std::int16_t> tail(1024*2,0);
        check(fifo.pop(tail.data(),1024),"pop the trimmed fifo");
        check(tail[tail.size()-2]==(4094&0x7fff),"newest audio survives the trim");
        check(fifo.trim(1024)==0,"trim on a short fifo is a no-op");
    }
    std::cout<<"PASS: audio FIFO round trip, overrun drop, latency trim, underflow, mono/stereo, resampling and reset\n";
}
