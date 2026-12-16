#pragma once
/* USB speech framing: 160 mono PCM16 samples / 10 ms at 16 kHz.
 * Independent IMA ADPCM blocks: predictor LE16, initial step index, reserved,
 * 159 low-nibble-first codes, padded to 84 bytes; ASCII base64 on one CDC line.
 * The line including A: and LF is 115 bytes, below the existing 128-byte limit. */
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#define DC_AUDIO_SAMPLES 160
#define DC_AUDIO_LINE 115
static const int dc_steps[89] = {
  7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,13899,15289,16818,18500,20350,22385,24623,27086,29794,32767
};
static const int dc_index_delta[8]={-1,-1,-1,-1,2,4,6,8};
static inline int dc_advance(int p,int *idx,unsigned n) {
    int step=dc_steps[*idx], d=step>>3;
    if(n&4)d+=step;
    if(n&2)d+=step>>1;
    if(n&1)d+=step>>2;
    p+=(n&8)?-d:d;
    if(p>32767)p=32767;
    if(p<-32768)p=-32768;
    *idx+=dc_index_delta[n&7];
    if(*idx<0)*idx=0;
    if(*idx>88)*idx=88;
    return p;
}
static const char dc_b64[]="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static inline int dc_b64_value(unsigned char c) {
    if(c>='A'&&c<='Z')return c-'A';
    if(c>='a'&&c<='z')return c-'a'+26;
    if(c>='0'&&c<='9')return c-'0'+52;
    if(c=='+')return 62;
    if(c=='/')return 63;
    return -1;
}
static inline void dc_audio_encode(const int16_t *pcm,uint8_t *line) {
    uint8_t b[84]={0};
    int p=pcm[0], idx=0, avg=0;
    for(int i=1;i<DC_AUDIO_SAMPLES;i++){int d=(int)pcm[i]-pcm[i-1];avg+=d<0?-d:d;}
    avg/=DC_AUDIO_SAMPLES-1;
    while(idx<88 && dc_steps[idx]<avg)idx++;
    b[0]=(uint8_t)p;b[1]=(uint8_t)((uint16_t)p>>8);b[2]=(uint8_t)idx;
    for(int i=1;i<DC_AUDIO_SAMPLES;i++){
        int d=(int)pcm[i]-p,step=dc_steps[idx];unsigned n=0;
        if(d<0){n=8;d=-d;} if(d>=step){n|=4;d-=step;}
        if(d>=(step>>1)){n|=2;d-=step>>1;} if(d>=(step>>2))n|=1;
        p=dc_advance(p,&idx,n); b[4+(i-1)/2]|=(uint8_t)(n<<(((i-1)&1)*4));
    }
    line[0]='A';line[1]=':';
    for(int i=0,j=2;i<84;i+=3,j+=4){
        unsigned v=((unsigned)b[i]<<16)|((unsigned)b[i+1]<<8)|b[i+2];
        line[j]=dc_b64[v>>18];line[j+1]=dc_b64[(v>>12)&63];line[j+2]=dc_b64[(v>>6)&63];line[j+3]=dc_b64[v&63];
    }
    line[114]='\n';
}
static inline bool dc_audio_decode(const char *line,size_t len,int16_t *pcm) {
    if(len!=114||line[0]!='A'||line[1]!=':')return false;
    uint8_t b[84];
    for(int i=2,j=0;i<114;i+=4,j+=3){
        int a=dc_b64_value(line[i]),c=dc_b64_value(line[i+1]),d=dc_b64_value(line[i+2]),e=dc_b64_value(line[i+3]);
        if(a<0||c<0||d<0||e<0)return false;
        unsigned v=(a<<18)|(c<<12)|(d<<6)|e;b[j]=v>>16;b[j+1]=v>>8;b[j+2]=v;
    }
    int idx=b[2];
    if(idx>88||b[3])return false;
    int p=(int16_t)((uint16_t)b[0]|((uint16_t)b[1]<<8));pcm[0]=(int16_t)p;
    for(int i=1;i<DC_AUDIO_SAMPLES;i++){unsigned n=(b[4+(i-1)/2]>>(((i-1)&1)*4))&15;p=dc_advance(p,&idx,n);pcm[i]=(int16_t)p;}
    return true;
}
