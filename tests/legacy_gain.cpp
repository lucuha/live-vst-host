// Small, trusted stereo effect used only by CTest, never installed.
#include <pluginterfaces/vst2.x/aeffect.h>
#include <cstring>
#include <cstddef>
#include <cmath>

static_assert(sizeof(AEffect)==192 && offsetof(AEffect, processReplacing)==120);
static_assert(sizeof(VstPinProperties)==128 && sizeof(VstTimeInfo)==88);
static_assert(sizeof(VstMidiSysexEvent)==48 && sizeof(VstMidiSysexEvent::dumpBytes)==4);
static_assert(offsetof(VstMidiSysexEvent,dumpBytes)==16 && offsetof(VstMidiSysexEvent,resvd1)==24 && offsetof(VstMidiSysexEvent,sysexDump)==32);
static_assert(sizeof(VstMidiEvent)==32 && offsetof(VstMidiEvent,midiData)==24);
static_assert(offsetof(MidiKeyName,keyName)==8 && sizeof(MidiKeyName)>=140);
static_assert(sizeof(VstSpeakerArrangement)==904 && sizeof(VstEvents)==32);
static_assert(kVstAutomationWriting==(1 << 6) && kVstAutomationReading==(1 << 7));

struct Gain {
    AEffect fx{};
    float gain = .5f;
    float rate = 0.f;
    int block = 0;
    bool active = false;
};

struct State {
    unsigned int magic = 0x4c684331;
    float gain;
};

static t_fstPtrInt dispatch(AEffect* fx, int op, int index, t_fstPtrInt value, void* ptr, float opt) {
    auto* g=static_cast<Gain*>(fx->object);
    switch (op) {
        case effClose: delete static_cast<Gain*>(fx->object); return 1;
        case effGetVstVersion: return 2400;
        case effGetPlugCategory:
        #ifdef LIVEHOST_TEST_SYNTH
            return kPlugCategSynth;
        #else
            return kPlugCategEffect;
        #endif
        case effSetSampleRate: g->rate=opt; return 1;
        case effSetBlockSize: g->block=int(value); return 1;
        case effMainsChanged: g->active=value!=0; return 1;
        case effGetChunk: {
            // Deliberately distinct from a parameter/program state.
            static thread_local State chunk;
            chunk.gain=g->gain;
            *static_cast<State**>(ptr)=&chunk;
            return sizeof chunk;
        }
        case effSetChunk:
            if (value==sizeof(State) && ptr!=nullptr) {
                State chunk;
                std::memcpy(&chunk,ptr,sizeof chunk);
                if (chunk.magic==State{}.magic && std::isfinite(chunk.gain)) {
                    g->gain=chunk.gain;
                    return 1;
                }
            }
            return 0;
        case effGetEffectName: case effGetProductString: std::strcpy(static_cast<char*>(ptr),"Host test gain"); return 1;
        case effGetVendorString: std::strcpy(static_cast<char*>(ptr),"LiveHost tests"); return 1;
        case effGetParamName: if (index==0) std::strcpy(static_cast<char*>(ptr),"Gain"); return index==0;
        case effCanBeAutomated: return index==0;
        case effGetProgramName: std::strcpy(static_cast<char*>(ptr),"Default"); return 1;
        default: return 0;
    }
}
extern "C" __declspec(dllexport) AEffect* VSTPluginMain(audioMasterCallback host) {
    if (!host || !host(nullptr,audioMasterVersion,0,0,nullptr,0)) return nullptr;
    auto* g = new Gain;
    auto& fx = g->fx;
    fx.magic = 0x56737450; fx.object = g; fx.uniqueID = 0x4c684731;
    fx.numInputs = fx.numOutputs = 2; fx.numParams = fx.numPrograms = 1;
    fx.version = 1; fx.flags = effFlagsCanReplacing | effFlagsProgramChunks; fx.dispatcher = dispatch;
   #ifdef LIVEHOST_TEST_SYNTH
    // Keep audio inputs so an input-count-only host would incorrectly accept it.
    fx.flags |= effFlagsIsSynth;
   #endif
    fx.setParameter = [](AEffect* f,int i,float v){ if (!i) static_cast<Gain*>(f->object)->gain=v; };
    fx.getParameter = [](AEffect* f,int i){ return i ? 0.f : static_cast<Gain*>(f->object)->gain; };
    fx.processReplacing = [](AEffect* f,float** in,float** out,int frames) {
        auto& g = *static_cast<Gain*>(f->object);
        const auto gain = g.active && g.rate>=44100.f && g.block>=frames ? g.gain : 0.f;
        for(int ch=0; ch<2; ++ch)
            for(int n=0; n<frames; ++n) out[ch][n] = in[ch][n]*gain;
    };
    return &fx;
}
