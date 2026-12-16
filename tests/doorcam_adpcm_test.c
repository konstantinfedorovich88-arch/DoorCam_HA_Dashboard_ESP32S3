/* From repository root:
 * cc -Wall -Wextra -Werror -I main tests/doorcam_adpcm_test.c -lm -o /tmp/dc_codec_test && /tmp/dc_codec_test
 */
#include "doorcam_adpcm.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
int main(void){int16_t x[160],y[160];uint8_t line[115];for(int k=0;k<20;k++){
 for(int i=0;i<160;i++) x[i]=(int16_t)(sin(i*.20)*k*1500);
 dc_audio_encode(x,line);assert(line[114]=='\n');assert(dc_audio_decode((char*)line,114,y));assert(y[0]==x[0]);
 double err=0,sig=0;for(int i=0;i<160;i++){double d=x[i]-y[i];err+=d*d;sig+=(double)x[i]*x[i];}if(k)assert(err<sig*.05);
 }
 for(int i=0;i<160;i++)x[i]=i%2?32767:-32768;
 dc_audio_encode(x,line);assert(dc_audio_decode((char*)line,114,y));assert(y[0]==-32768);
 for(int i=0;i<160;i++)x[i]=0;
 dc_audio_encode(x,line);assert(dc_audio_decode((char*)line,114,y));
 for(int i=0;i<160;i++)assert(abs(y[i])<=10);
 assert(!dc_audio_decode((char*)line,113,y));
 line[6]='!';assert(!dc_audio_decode((char*)line,114,y));puts("ADPCM round-trip OK");}
