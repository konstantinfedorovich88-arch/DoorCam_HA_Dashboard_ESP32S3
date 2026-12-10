#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#define DCU_MAX_PAYLOAD 640u
#define DCU_HEADER 12u
#define DCU_MAX_FRAME 656u
enum { DCU_PING=1, DCU_PONG=2, DCU_PCM=3, DCU_STATUS=4 };
static inline uint32_t dcu_get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24);
}
static inline void dcu_put32(uint8_t *p,uint32_t v) {
    for(unsigned i=0;i<4;i++) p[i]=(uint8_t)(v>>(8*i));
}
static inline uint32_t dcu_crc32(const uint8_t *p,size_t n) {
    uint32_t c=UINT32_MAX;
    while(n--) { c^=*p++; for(unsigned i=0;i<8;i++) c=(c>>1)^(0xedb88320u & (0u-(c&1u))); }
    return ~c;
}
static inline size_t dcu_encode(uint8_t *out,size_t cap,uint8_t type,uint32_t seq,const uint8_t *payload,size_t len) {
    if(!out || len>DCU_MAX_PAYLOAD || cap<len+16 || (len&&!payload) || type<1 || type>4 || (type==DCU_PCM && len!=640)) return 0;
    memcpy(out,"DCU1",4); out[4]=type; out[5]=0; out[6]=(uint8_t)len; out[7]=(uint8_t)(len>>8);
    dcu_put32(out+8,seq); if(len) memcpy(out+12,payload,len);
    dcu_put32(out+12+len,dcu_crc32(out,12+len)); return len+16;
}
typedef struct { uint8_t data[DCU_MAX_FRAME]; size_t used; uint32_t crc_errors,header_errors,frames; } dcu_parser_t;
typedef void (*dcu_rx_fn)(void *ctx,uint8_t type,uint32_t seq,const uint8_t *payload,size_t len);
static inline void dcu_drop(dcu_parser_t *p,size_t n) {
    p->used-=n; memmove(p->data,p->data+n,p->used);
}
/* Single-owner parser. Callback payload is valid only during callback; do not reenter. */
static inline void dcu_feed(dcu_parser_t *p,const uint8_t *data,size_t n,dcu_rx_fn cb,void *ctx) {
    while(n--) {
        p->data[p->used++]=*data++;
        for(;;) {
            if(p->used<4) break;
            if(memcmp(p->data,"DCU1",4)) { dcu_drop(p,1); continue; }
            if(p->used<12) break;
            size_t len=(size_t)p->data[6]|((size_t)p->data[7]<<8);
            uint8_t type=p->data[4];
            if(len>640 || p->data[5] || type<1 || type>4 || (type==DCU_PCM && len!=640)) { p->header_errors++; dcu_drop(p,1); continue; }
            size_t total=len+16;
            if(p->used<total) break;
            if(dcu_get32(p->data+12+len)!=dcu_crc32(p->data,12+len)) { p->crc_errors++; dcu_drop(p,1); continue; }
            p->frames++;
            if(cb) cb(ctx,type,dcu_get32(p->data+8),p->data+12,len);
            dcu_drop(p,total);
        }
    }
}
