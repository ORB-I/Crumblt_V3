#include "crumblt/core/sha256.hpp"
#include <array>
#include <cstdint>
#include <algorithm>
#include <cstring>
#include <fstream>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <bcrypt.h>
#endif
namespace crumblt::crypto {
namespace {
struct Sha256 {
    uint32_t h[8]{0x6a09e667u,0xbb67ae85u,0x3c6ef372u,0xa54ff53au,0x510e527fu,0x9b05688cu,0x1f83d9abu,0x5be0cd19u};
    uint64_t len{0};
    unsigned char buf[64]{};
    size_t buflen{0};
    static uint32_t rotr(uint32_t x, int n){ return (x>>n)|(x<<(32-n)); }
    void block(const unsigned char* p){
        static const uint32_t K[64]={0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u};
        uint32_t w[64];
        for(int i=0;i<16;i++) w[i]=(uint32_t(p[i*4])<<24)|(uint32_t(p[i*4+1])<<16)|(uint32_t(p[i*4+2])<<8)|uint32_t(p[i*4+3]);
        for(int i=16;i<64;i++){ uint32_t s0=rotr(w[i-15],7)^rotr(w[i-15],18)^(w[i-15]>>3); uint32_t s1=rotr(w[i-2],17)^rotr(w[i-2],19)^(w[i-2]>>10); w[i]=w[i-16]+s0+w[i-7]+s1; }
        uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
        for(int i=0;i<64;i++){ uint32_t S1=rotr(e,6)^rotr(e,11)^rotr(e,25); uint32_t ch=(e&f)^((~e)&g); uint32_t t1=hh+S1+ch+K[i]+w[i]; uint32_t S0=rotr(a,2)^rotr(a,13)^rotr(a,22); uint32_t mj=(a&b)^(a&c)^(b&c); uint32_t t2=S0+mj; hh=g;g=f;f=e;e=d+t1;d=c;c=b;b=a;a=t1+t2; }
        h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;h[5]+=f;h[6]+=g;h[7]+=hh;
    }
    void update(const unsigned char* p, size_t n){ len+=n; while(n>0){ size_t take=std::min(n, 64-buflen); std::memcpy(buf+buflen,p,take); buflen+=take; p+=take; n-=take; if(buflen==64){ block(buf); buflen=0; } } }
    void finish(unsigned char out[32]){ uint64_t bits=len*8;
        buf[buflen++]=0x80; if(buflen==64){ block(buf); buflen=0; }
        while(buflen!=56){ buf[buflen++]=0; if(buflen==64){ block(buf); buflen=0; } }
        for(int i=0;i<8;i++) buf[56+i]=static_cast<unsigned char>((bits>>(56-8*i))&0xff);
        block(buf);
        for(int i=0;i<8;i++){ out[i*4]=static_cast<unsigned char>((h[i]>>24)&0xff); out[i*4+1]=static_cast<unsigned char>((h[i]>>16)&0xff); out[i*4+2]=static_cast<unsigned char>((h[i]>>8)&0xff); out[i*4+3]=static_cast<unsigned char>(h[i]&0xff); }
    }
};
} // namespace
namespace {
std::string hex_of(const unsigned char* bytes, size_t size) {
    static const char* hex="0123456789abcdef"; std::string r; r.reserve(size * 2);
    for(size_t i=0;i<size;i++){ r.push_back(hex[bytes[i]>>4]); r.push_back(hex[bytes[i]&15]); }
    return r;
}
}
std::string sha256_hex(const std::string& input){
    Sha256 s; s.update(reinterpret_cast<const unsigned char*>(input.data()), input.size());
    unsigned char out[32]; s.finish(out);
    return hex_of(out, 32);
}
std::string hmac_sha256_hex(const std::string& key, const std::string& message){
    unsigned char k[64]{};
    if (key.size() > 64) {
        Sha256 ks; ks.update(reinterpret_cast<const unsigned char*>(key.data()), key.size());
        ks.finish(k);
    } else if (!key.empty()) {
        std::memcpy(k, key.data(), key.size());
    }
    unsigned char ipad[64], opad[64];
    for (size_t i = 0; i < 64; ++i) {
        ipad[i] = static_cast<unsigned char>(k[i] ^ 0x36);
        opad[i] = static_cast<unsigned char>(k[i] ^ 0x5c);
    }
    unsigned char inner[32];
    {
        Sha256 s; s.update(ipad, 64);
        s.update(reinterpret_cast<const unsigned char*>(message.data()), message.size());
        s.finish(inner);
    }
    unsigned char outer[32];
    {
        Sha256 s; s.update(opad, 64);
        s.update(inner, 32);
        s.finish(outer);
    }
    return hex_of(outer, 32);
}
bool constant_time_equal(const std::string& a, const std::string& b){
    if(a.size()!=b.size()) return false;
    unsigned char diff=0; for(size_t i=0;i<a.size();i++) diff|=static_cast<unsigned char>(a[i]^b[i]); return diff==0;
}
bool secure_random_bytes(void* buffer, size_t size){
    if(!buffer) return false; if(size==0) return true;
#ifdef _WIN32
    return BCryptGenRandom(nullptr, static_cast<PUCHAR>(buffer), static_cast<ULONG>(size), BCRYPT_USE_SYSTEM_PREFERRED_RNG)==0;
#else
    std::ifstream f("/dev/urandom", std::ios::binary); if(!f) return false;
    return static_cast<bool>(f.read(static_cast<char*>(buffer), static_cast<std::streamsize>(size)));
#endif
}
std::string generate_opaque_token(){
    std::array<unsigned char,32> raw{}; if(!secure_random_bytes(raw.data(), raw.size())) return {};
    static const char* t="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out; out.reserve(43);
    for(size_t i=0;i<raw.size();i+=3){ uint32_t v=(uint32_t(raw[i])<<16); size_t rem=raw.size()-i; if(rem>1) v|=(uint32_t(raw[i+1])<<8); if(rem>2) v|=raw[i+2]; out.push_back(t[(v>>18)&63]); out.push_back(t[(v>>12)&63]); if(rem>1) out.push_back(t[(v>>6)&63]); if(rem>2) out.push_back(t[v&63]); }
    return out;
}
} // namespace crumblt::crypto