/* cc -O2 -Wall -Wextra -Werror -I main tests/doorcam_feedback_test.c -lm -o feedback_test && ./feedback_test */
#include "doorcam_feedback.h"
#include "doorcam_adpcm.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
static uint32_t random_state=1;
static int16_t noise(void){random_state=random_state*1664525U+1013904223U;return (int16_t)((random_state>>16)%8001)-4000;}
static void sine_block(int16_t *pcm,unsigned block,double hz,double level,bool square)
{
    for(unsigned i=0;i<DC_FB_BLOCK;i++){
        double x=sin(6.283185307179586*hz*(block*DC_FB_BLOCK+i)/16000.0);
        pcm[i]=(int16_t)(level*(square?(x<0?-1:1):x));
    }
}
int main(void)
{
    int16_t pcm[DC_FB_BLOCK],decoded[DC_FB_BLOCK];
    uint8_t line[DC_AUDIO_LINE];
    dc_feedback_t fb;
    const double tones[]={400,450,975,1700,2350,3890,5210,6900,7190};
    for(unsigned f=0;f<sizeof(tones)/sizeof(tones[0]);f++){
        dc_feedback_init(&fb);
        for(unsigned b=0;b<12;b++){
            sine_block(pcm,b,tones[f],12000,false);
            dc_audio_encode(pcm,line);
            assert(dc_audio_decode((char*)line,DC_AUDIO_LINE-1,decoded));
            dc_feedback_update(&fb,decoded,true);
        }
        printf("%.0f Hz: gain=%u/256 cuts=%u\n",tones[f],fb.gain_q8,fb.events);
        assert(fb.gain_q8<=64&&fb.events>=1);
    }
    dc_feedback_init(&fb);
    for(unsigned b=0;b<36;b++){
        sine_block(pcm,b,2150,28000,true);
        dc_feedback_update(&fb,pcm,true);
    }
    assert(fb.gain_q8<=16);
    unsigned held=fb.gain_q8;
    for(unsigned b=0;b<100;b++)dc_feedback_update(&fb,pcm,false);
    assert(fb.gain_q8==held);
    for(unsigned b=0;b<500;b++)dc_feedback_update(&fb,pcm,false);
    assert(fb.gain_q8==256);
    dc_feedback_init(&fb);
    for(unsigned b=0;b<400;b++){
        for(unsigned i=0;i<DC_FB_BLOCK;i++)pcm[i]=noise();
        dc_feedback_update(&fb,pcm,true);
    }
    assert(fb.gain_q8==256&&fb.events==0);
    dc_feedback_init(&fb);
    for(unsigned b=0;b<100;b++){
        for(unsigned i=0;i<DC_FB_BLOCK;i++){
            double t=(b*DC_FB_BLOCK+i)/16000.0;
            pcm[i]=(int16_t)(2500*sin(6.2831853*180*t)+2200*sin(6.2831853*540*t)+
                1800*sin(6.2831853*1080*t)+1600*sin(6.2831853*2160*t)+noise()/4);
        }
        dc_feedback_update(&fb,pcm,true);
    }
    assert(fb.gain_q8==256&&fb.events==0);
    puts("Feedback tone attenuation, hold/recovery, noise and multi-tone speech proxy OK");
    return 0;
}
