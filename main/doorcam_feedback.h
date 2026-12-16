#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Simple anti-howling guard for live 16 kHz mono playback, 160 samples/block.
 * No new DMA buffers, dynamic allocations, FFT, or additional worker task.
 * Detect sustained narrow-band audio (400 Hz..7.2 kHz), attenuate the speaker
 * after its AGC/compressor, hold, then slowly return to the selected volume.
 * This is not acoustic echo cancellation. It intentionally leaves speech and
 * the saved volume alone unless a stable tone is detected. */
#define DC_FB_BLOCK 160
#define DC_FB_FULL 256U
#define DC_FB_MIN 4U
#define DC_FB_HOLD 200U /* 2 seconds at 10 ms/block */
typedef struct {
    unsigned gain_q8,hold,streak,last_bin,scan_phase,events,min_gain_q8;
} dc_feedback_t;
static inline void dc_feedback_init(dc_feedback_t *s)
{
    *s=(dc_feedback_t){.gain_q8=DC_FB_FULL,.min_gain_q8=DC_FB_FULL};
}
static const float dc_fb_coeff[]={
    1.97537668f, 1.96157056f, 1.94473984f, 1.92491047f, 1.90211303f, 1.87638267f, 1.84775907f, 1.81628635f,
    1.78201305f, 1.74499201f, 1.70528033f, 1.66293922f, 1.61803399f, 1.57063386f, 1.52081193f, 1.46864502f,
    1.41421356f, 1.35760149f, 1.29889610f, 1.23818790f, 1.17557050f, 1.11114047f, 1.04499713f, 0.97724248f,
    0.90798100f, 0.83731948f, 0.76536686f, 0.69223411f, 0.61803399f, 0.54288090f, 0.46689073f, 0.39018064f,
    0.31286893f, 0.23507479f, 0.15691819f, 0.07851963f, 0.00000000f, -0.07851963f, -0.15691819f, -0.23507479f,
    -0.31286893f, -0.39018064f, -0.46689073f, -0.54288090f, -0.61803399f, -0.69223411f, -0.76536686f, -0.83731948f,
    -0.90798100f, -0.97724248f, -1.04499713f, -1.11114047f, -1.17557050f, -1.23818790f, -1.29889610f, -1.35760149f,
    -1.41421356f, -1.46864502f, -1.52081193f, -1.57063386f, -1.61803399f, -1.66293922f, -1.70528033f, -1.74499201f,
    -1.78201305f, -1.81628635f, -1.84775907f, -1.87638267f, -1.90211303f
};

/* Return the dominant bin only if three adjacent bins contain most of the
 * AC power. Summing neighbors makes the detector tolerant of off-bin tones
 * and ADPCM quantization. Skip quiet blocks to avoid unnecessary work. */
static inline unsigned dc_feedback_bin(const int16_t *pcm)
{
    int32_t sum=0;
    for(unsigned i=0;i<DC_FB_BLOCK;i++)sum+=pcm[i];
    const float mean=(float)sum/DC_FB_BLOCK;
    float energy=0,peak=0;
    for(unsigned i=0;i<DC_FB_BLOCK;i++){
        float v=pcm[i]-mean;energy+=v*v;
        float mag=v<0?-v:v;
        if(mag>peak)peak=mag;
    }
    if(energy<DC_FB_BLOCK*180.0f*180.0f)return 0;
    float best=0,left=0,center=0;
    unsigned bin=0;
    for(unsigned k=0;k<sizeof(dc_fb_coeff)/sizeof(dc_fb_coeff[0]);k++){
        float q0=0,q1=0;
        const float coeff=dc_fb_coeff[k];
        for(unsigned i=0;i<DC_FB_BLOCK;i++){
            float q=(float)pcm[i]-mean+coeff*q0-q1;
            q1=q0;q0=q;
        }
        float power=q0*q0+q1*q1-coeff*q0*q1;
        if(power<0)power=0;
        if(k>=1){
            float cluster=left+center+power;
            if(cluster>best){best=cluster;bin=k+3;}
        }
        left=center;center=power;
    }
    if(left+center>best){best=left+center;bin=72;}
    /* Parseval: a real signal's one-sided spectral power is N*energy/2. */
    /* Saturated feedback has strong harmonics, so allow a lower ratio
     * only for low-crest-factor signals (near a clipped/square waveform). */
    float ratio=peak*peak*DC_FB_BLOCK<1.7f*energy?0.58f:0.72f;
    return best>=ratio*(0.5f*DC_FB_BLOCK*energy)?bin:0;
}

/* Called once per audio block, whether received or silent. Search every
 * second block (50 scans/sec) so cost is bounded. First cut by 12 dB, then
 * another 6 dB per persistent detection, down to -36 dB if needed.
 * Recover by one Q8 unit per block, after the hold period. */
static inline unsigned dc_feedback_update(dc_feedback_t *s,const int16_t *pcm,bool received)
{
    if(s->hold)s->hold--;
    else if(s->gain_q8<DC_FB_FULL)s->gain_q8++;
    if(!received){s->streak=0;s->last_bin=0;return s->gain_q8;}
    if(++s->scan_phase&1U)return s->gain_q8;
    unsigned bin=dc_feedback_bin(pcm);
    if(!bin){s->streak=0;s->last_bin=0;return s->gain_q8;}
    if(s->last_bin && bin+1>=s->last_bin && s->last_bin+1>=bin)s->streak++;
    else s->streak=1;
    s->last_bin=bin;
    if(s->streak>=3){
        s->hold=DC_FB_HOLD;s->streak=0;
        unsigned next=s->gain_q8>64?64:s->gain_q8/2;
        if(next<DC_FB_MIN)next=DC_FB_MIN;
        if(next<s->gain_q8){
            s->gain_q8=next;s->events++;
            if(next<s->min_gain_q8)s->min_gain_q8=next;
        }
    }
    return s->gain_q8;
}
