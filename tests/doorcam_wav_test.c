#include "../main/doorcam_wav.h"
#include <assert.h>
#include <stdio.h>
static void w32(uint8_t *p,unsigned v){p[0]=v;p[1]=v>>8;p[2]=v>>16;p[3]=v>>24;}
static void w16(uint8_t *p,unsigned v){p[0]=v;p[1]=v>>8;}
int main(void){
    uint8_t wav[48]={0};
    memcpy(wav,"RIFF",4);w32(wav+4,40);memcpy(wav+8,"WAVEfmt ",8);w32(wav+16,16);
    w16(wav+20,1);w16(wav+22,1);w32(wav+24,16000);w32(wav+28,32000);
    w16(wav+32,2);w16(wav+34,16);memcpy(wav+36,"data",4);w32(wav+40,4);
    const uint8_t *data;size_t len;
    assert(dc_wav_pcm(wav,sizeof(wav),&data,&len)&&data==wav+44&&len==4);
    assert(!dc_wav_pcm(wav,47,&data,&len));
    w32(wav+40,0xffffffff);assert(!dc_wav_pcm(wav,sizeof(wav),&data,&len));w32(wav+40,4);
    w16(wav+22,2);assert(!dc_wav_pcm(wav,sizeof(wav),&data,&len));w16(wav+22,1);
    w32(wav+24,44100);assert(!dc_wav_pcm(wav,sizeof(wav),&data,&len));w32(wav+24,16000);
    w32(wav+40,3);assert(!dc_wav_pcm(wav,sizeof(wav),&data,&len));
    puts("WAV parser tests passed");
}
