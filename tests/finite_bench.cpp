#include "../src/FiniteSignal.h"
#include <algorithm>
#include <cmath>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <vector>

static bool reference(const float* p,int n) {
    for (int i=0;i<n;++i) if (!std::isfinite(p[i])) return false;
    return true;
}
using Scan = bool(*)(const float*,int);
static Scan volatile oldScan = reference, newScan = live::allFinite;
static volatile unsigned sink;
static double bench(Scan f,const float* p,int n,int rounds){
    unsigned sum=0;
    auto start=std::chrono::steady_clock::now();
    for(int i=0;i<rounds;++i) sum+=f(p+(i%7),n);
    sink=sum;
    return std::chrono::duration<double,std::nano>(std::chrono::steady_clock::now()-start).count()/rounds;
}
int main(int argc,char**){
    std::array<float,520> x{};
    unsigned s=42;
    for(float& v:x){ s=s*1664525u+1013904223u; v=float(int(s>>8)-8388608)/8388608.f; }
    for(int align=0;align<4;++align) for(int n : {0,1,2,3,4,7,15,16,17,63,64,127,128,255,256,511}) {
        auto *p=x.data()+align;
        if(!live::allFinite(p,n)) return 1;
        for(int j=0;j<n;++j) for(unsigned bits : {0u,0x80000000u,1u,0x7f7fffffu,0xff7fffffu,0x7f800000u,0xff800000u,0x7fc00001u,0xffc00100u,0x7f800123u,0xff800001u}){
            auto old=p[j]; p[j]=std::bit_cast<float>(bits);
            if(((bits & 0x7f800000u) != 0x7f800000u) != live::allFinite(p,n)) return 2;
            p[j]=old;
        }
    }
    if(argc==1) return 0;
    std::puts("frames,baseline_ns_per_channel,simd_ns_per_channel,ratio");
    for(int n : {16,32,64,128,256,512}) {
        std::array<double,9> a{},b{};
        for(int i=-1;i<9;++i){
            double aa,bb;
            if(i%2==0){aa=bench(oldScan,x.data(),n,250000);bb=bench(newScan,x.data(),n,250000);}
            else {bb=bench(newScan,x.data(),n,250000);aa=bench(oldScan,x.data(),n,250000);}
            if(i>=0){a[i]=aa;b[i]=bb;}
        }
        std::sort(a.begin(),a.end());std::sort(b.begin(),b.end());
        std::printf("%d,%.2f,%.2f,%.2f\n",n,a[4],b[4],a[4]/b[4]);
    }
}