#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Simple anti-howling guard for live 16 kHz mono playback, 160 samples/block.
 * No new DMA buffers, dynamic allocations, FFT, or additional worker task.
 * Detect sustained narrow-band audio (400 Hz..7.2 kHz), attenuate the speaker
 * after its AGC/compressor and add narrow stop bands at detected frequencies.
 * Keep the learned maximum gain until the viewer closes: repeated feedback
 * must not produce periodic whistles as gain recovers.
 * This is not acoustic echo cancellation. Saved volume is not changed. */
#define DC_FB_BLOCK 160
#define DC_FB_FULL 256U
#define DC_FB_MIN 4U
#define DC_FB_HOLD 300U /* 3 seconds at 10 ms/block */
#define DC_FB_NOTCHES 2U
typedef struct {
    unsigned bin;
    float c,z1,z2;
} dc_feedback_notch_t;
typedef struct {
    unsigned gain_q8,ceiling_q8,hold,streak,last_bin,scan_phase,events,min_gain_q8;
    unsigned recurrences,notch_count;
    bool recovered;
    dc_feedback_notch_t notch[DC_FB_NOTCHES];
} dc_feedback_t;
static inline void dc_feedback_init(dc_feedback_t *s)
{
    *s=(dc_feedback_t){.gain_q8=DC_FB_FULL,.ceiling_q8=DC_FB_FULL,.min_gain_q8=DC_FB_FULL};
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
            if(cluster>best){
                best=cluster;
                /* Tune the notch to the strongest bin rather than the
                 * middle of the three-bin cluster. */
                bin=power>center && power>left?k+4:left>center?k+2:k+3;
            }
        }
        left=center;center=power;
    }
    if(left+center>best){best=left+center;bin=left>center?71:72;}
    /* Parseval: a real signal's one-sided spectral power is N*energy/2. */
    /* Saturated feedback has strong harmonics, so allow a lower ratio
     * only for low-crest-factor signals (near a clipped/square waveform). */
    float ratio=peak*peak*DC_FB_BLOCK<1.7f*energy?0.58f:0.72f;
    return best>=ratio*(0.5f*DC_FB_BLOCK*energy)?bin:0;
}

/* Place at most two fixed notches for the current viewing session.
 * A nearby bin belongs to the same resonance: don't repeatedly retune.
 * The second notch handles an independent resonance without more memory
 * allocation. The broadband gain ceiling remains effective if both are used. */
static inline void dc_feedback_tune(dc_feedback_t *s,unsigned bin)
{
    if(bin<4||bin>72)return;
    for(unsigned i=0;i<s->notch_count;i++){
        unsigned old=s->notch[i].bin;
        if(bin+1>=old && old+1>=bin)return;
    }
    if(s->notch_count>=DC_FB_NOTCHES)return;
    s->notch[s->notch_count++]=(dc_feedback_notch_t){.bin=bin,.c=dc_fb_coeff[bin-4]};
}

/* Two-pole notch, pole radius 0.90. Attenuates the detected 100 Hz bin
 * and its neighbors without muting the broad speech spectrum.
 * Transposed direct form II, unity-ish passband, bounded stable states.
 * Run after the speech compressor and before the broadband gain guard. */
static inline int32_t dc_feedback_filter(dc_feedback_t *s,int32_t sample)
{
    if(!s->notch_count)return sample;
    float x=(float)sample;
    for(unsigned i=0;i<s->notch_count;i++){
        dc_feedback_notch_t *n=&s->notch[i];
        float y=0.95f*x+n->z1;
        n->z1=-0.95f*n->c*x+0.90f*n->c*y+n->z2;
        n->z2=0.95f*x-0.81f*y;
        x=y;
    }
    if(x>30000.0f)x=30000.0f;
    if(x<-30000.0f)x=-30000.0f;
    return (int32_t)x;
}

/* Search every second 10 ms block. Cut immediately after three detections;
 * subsequent continuous tones reduce gain further. The first detection also
 * sets a 75% ceiling. If the tone returns after gain recovery, lock the
 * ceiling at the successful lower gain for the rest of the session.
 * Closing/reopening the viewer starts a new acoustic calibration. */
static inline unsigned dc_feedback_update(dc_feedback_t *s,const int16_t *pcm,bool received)
{
    if(s->hold)s->hold--;
    else if(s->gain_q8<s->ceiling_q8){s->gain_q8++;s->recovered=true;}
    if(!received){s->streak=0;s->last_bin=0;return s->gain_q8;}
    if(++s->scan_phase&1U)return s->gain_q8;
    unsigned bin=dc_feedback_bin(pcm);
    if(!bin){s->streak=0;s->last_bin=0;return s->gain_q8;}
    if(s->last_bin && bin+1>=s->last_bin && s->last_bin+1>=bin)s->streak++;
    else s->streak=1;
    s->last_bin=bin;
    if(s->streak>=3){
        s->hold=DC_FB_HOLD;s->streak=0;
        dc_feedback_tune(s,bin);
        unsigned next=s->gain_q8>64?64:s->gain_q8/2;
        if(next<DC_FB_MIN)next=DC_FB_MIN;
        if(next<s->gain_q8){
            if(!s->events){
                unsigned cap=s->gain_q8*3/4;
                if(cap<next)cap=next;
                if(cap<s->ceiling_q8)s->ceiling_q8=cap;
            }else if(s->recovered){
                /* The previous gain recovery caused another whistle.
                 * Keep the newly reduced level as a ceiling; no sawtooth. */
                if(next<s->ceiling_q8)s->ceiling_q8=next;
                s->recurrences++;
            }
            s->recovered=false;
            s->gain_q8=next;s->events++;
            if(next<s->min_gain_q8)s->min_gain_q8=next;
        }
    }
    return s->gain_q8;
}
