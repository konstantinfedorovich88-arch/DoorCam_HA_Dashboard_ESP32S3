#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
/* TALK:<session>:<state>\n; requests 0=stop, 1=start/renew;
 * replies 0=stopped, 1=active, 2=denied. Session 0 is reserved.
 * Packed representation permits atomic publication of id and state together. */
#define DC_TALK_ID_MAX 0x3fffffffU
#define DC_TALK_STOPPED 0U
#define DC_TALK_ON 1U
#define DC_TALK_DENIED 2U
static inline unsigned dc_talk_pack(unsigned id,unsigned state){return (id<<2)|state;}
static inline unsigned dc_talk_id(unsigned value){return value>>2;}
static inline unsigned dc_talk_state(unsigned value){return value&3U;}
static inline bool dc_talk_parse(const char *line,unsigned max_state,unsigned *result)
{
    if(strncmp(line,"TALK:",5))return false;
    const char *p=line+5;
    unsigned id=0;
    if(*p<'0'||*p>'9')return false;
    while(*p>='0'&&*p<='9'){
        unsigned digit=(unsigned)(*p++-'0');
        if(id>(DC_TALK_ID_MAX-digit)/10U)return false;
        id=id*10U+digit;
    }
    if(!id||*p++!=':')return false;
    if(*p<'0'||*p>'2'||p[1])return false;
    unsigned state=(unsigned)(*p-'0');
    if(state>max_state)return false;
    *result=dc_talk_pack(id,state);
    return true;
}
