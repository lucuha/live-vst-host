#include "../src/RealtimeSwitch.h"
#include "../src/MidiControls.h"
#include "../src/DelayLine.h"
#include <cstdlib>
#include <iostream>
#include <thread>

static void check(bool result) {
    if (!result) { std::cerr << "Live switch test failed\n"; std::exit(1); }
}
int main() {
    for (int delay : {0,1,128,1024}) {
        live::DelayLine line;
        line.prepare(delay);
        std::array<float,2060> fast{}, slow{};
        fast[0] = 1.f;
        slow[std::size_t(delay)] = 1.f;
        int start = 0;
        for (int n : {7,121,129,1024,779}) {
            line.process(fast.data()+start,n);
            start += n;
        }
        for (int j=0;j<int(fast.size());++j)
            check(.5f*(fast[std::size_t(j)]+slow[std::size_t(j)])==(j==delay ? 1.f : 0.f));
    }
    live::MidiControls midi;
    const int key = midi.key(3,11), other = midi.key(16,119);
    check(key>=0 && other==midi.keyCount-1 && midi.key(1,120)<0 && midi.key(0,11)<0);
    check(midi.channel(key)==3 && midi.controller(key)==11);
    midi.receive(3,11,0);
    check(midi.take(key)==0 && midi.take(key)==-1);
    midi.receive(3,11,127);
    midi.stop();
    check(midi.take(key)==-1);
    midi.waitForKnob();
    midi.receive(16,119,127);
    check(midi.learnedKey()<0);
    midi.waitForCc();
    midi.receive(1,123,0);
    midi.receive(16,119,33);
    midi.receive(3,11,99);
    check(midi.learnedKey()==other && midi.take(other)==-1);
    midi.stop();
    midi.receive(3,11,16);
    midi.receive(3,11,127);
    check(midi.take(key)==127 && midi.take(other)==-1);
    midi.receive(3,11,4);
    midi.receiveProgram(0);
    check(midi.take(key)==-1 && midi.takeProgram()==0 && midi.take(key)==-1);
    midi.waitForCc();
    midi.receive(3,11,7);
    midi.receiveProgram(9);
    midi.receive(3,11,99);
    check(midi.learnedKey()<0 && midi.take(key)==-1 && midi.takeProgram()==9 && midi.take(key)==99);
    midi.receiveProgram(18);
    midi.receive(3,11,11);
    midi.receiveProgram(19);
    midi.receive(3,11,22);
    midi.discardFailedProgramControls();
    check(midi.takeProgram()==19 && midi.take(key)==22);
    for (int rate : {44100,48000,88200,96000,176400,192000}) {
        for (int latency : {0,1,17,513,4096}) {
            live::SwitchEnvelope e;
            e.begin(latency,rate);
            for (int i=0; i<latency; ++i) check(e.next()==0.f && !e.finished());
            float previous=0.f;
            int n=0;
            while (!e.finished()) {
                float gain=e.next();
                check(gain>previous && gain<=1.f);
                check(std::abs((.5f*(1.f-gain)+.5f*gain) - .5f)<1.e-6f);
                check(++n<=rate);
                previous=gain;
            }
            check(n==std::lround(rate*.012) && previous==1.f && e.next()==1.f);
        }
    }
    live::OutputGate gate;
    check(!gate.enable(gate.snapshot()));
    gate.started();
    const auto firstStart = gate.snapshot();
    check(live::OutputGate::isOnline(firstStart) && !live::OutputGate::isEnabled(firstStart));
    check(gate.enable(firstStart) && live::OutputGate::isEnabled(gate.snapshot()));
    gate.mute();
    check(!gate.enable(firstStart) && !live::OutputGate::isEnabled(gate.snapshot()));
    const auto stale = gate.snapshot();
    gate.stopped();
    gate.started();
    check(!gate.enable(stale) && !live::OutputGate::isEnabled(gate.snapshot()));
    check(gate.enable(gate.snapshot()) && live::OutputGate::isEnabled(gate.snapshot()));
    gate.stopped();
    check(!gate.enable(gate.snapshot()) && !live::OutputGate::isEnabled(gate.snapshot()));
    struct Node { std::atomic<int> pins{0}; };
    Node a,b;
    live::Mailbox<Node> mailbox;
    mailbox.publish(&a);
    mailbox.publish(&b);
    check(a.pins==0 && b.pins==1 && mailbox.take()==&b && !mailbox.take());
    b.pins.fetch_sub(1);
    std::atomic<bool> done{false};
    std::thread worker([&] {
        for (int i=0; i<200000; ++i) mailbox.publish((i&1) ? &a : &b);
        done.store(true);
    });
    while (!done.load()) {
        if (auto* p = mailbox.take()) check(p->pins.fetch_sub(1) > 0);
    }
    worker.join();
    if (auto* p = mailbox.take()) check(p->pins.fetch_sub(1) > 0);
    check(!mailbox.take() && a.pins==0 && b.pins==0);
    check(live::safeOutput(NAN)==0.f && live::safeOutput(INFINITY)==0.f);
    check(live::safeOutput(3.f)==1.f && live::safeOutput(-4.f)==-1.f);
    std::cout << "30 transition tests and 200000 mailbox publishes passed\n";
}