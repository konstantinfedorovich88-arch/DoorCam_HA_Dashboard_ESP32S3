#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>
static inline uint32_t dc_le32(const uint8_t *p){return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static inline uint16_t dc_le16(const uint8_t *p){return (uint16_t)(p[0]|p[1]<<8);}
/* Accept only 16kHz, mono, signed PCM16; reject malformed chunk lengths. */
static inline bool dc_wav_pcm(const uint8_t *p,size_t n,const uint8_t **data,size_t *size)
{
    if(n<44||memcmp(p,"RIFF",4)||memcmp(p+8,"WAVE",4)||dc_le32(p+4)!=n-8)return false;
    bool fmt=false;*data=NULL;*size=0;
    for(size_t off=12;off<n;){
        if(n-off<8)return false;
        size_t len=dc_le32(p+off+4),start=off+8;
        if(len>n-start || (len&1)>n-start-len)return false;
        if(!memcmp(p+off,"fmt ",4)){
            if(fmt||len<16||dc_le16(p+start)!=1||dc_le16(p+start+2)!=1||
                dc_le32(p+start+4)!=16000||dc_le32(p+start+8)!=32000||
                dc_le16(p+start+12)!=2||dc_le16(p+start+14)!=16)return false;
            fmt=true;
        }else if(!memcmp(p+off,"data",4)){
            if(*data||!len||(len&1))return false;
            *data=p+start;*size=len;
        }
        off=start+len+(len&1);
    }
    return fmt&&*data;
}
