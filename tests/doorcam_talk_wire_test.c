/* cc -Wall -Wextra -Werror -I main tests/doorcam_talk_wire_test.c -o talk_test && ./talk_test */
#include "doorcam_talk_wire.h"
#include <assert.h>
#include <stdio.h>
int main(void)
{
    unsigned v=0;
    assert(dc_talk_parse("TALK:1:1",DC_TALK_ON,&v));
    assert(dc_talk_id(v)==1 && dc_talk_state(v)==DC_TALK_ON);
    assert(dc_talk_parse("TALK:1073741823:2",DC_TALK_DENIED,&v));
    assert(dc_talk_id(v)==DC_TALK_ID_MAX && dc_talk_state(v)==DC_TALK_DENIED);
    assert(dc_talk_parse("TALK:42:0",DC_TALK_ON,&v));
    assert(dc_talk_id(v)==42 && dc_talk_state(v)==DC_TALK_STOPPED);
    const char *bad[]={"", "TALK:", "TALK:1", "TALK:1:", "TALK:0:1",
        "TALK:-1:1","TALK: 1:1","TALK:1073741824:1","TALK:42949672961:1",
        "TALK:1:3","TALK:1:10","TALK:1:1x","TALK:1:2","TALK:1:1\n"};
    for(unsigned i=0;i<sizeof(bad)/sizeof(bad[0]);i++)
        assert(!dc_talk_parse(bad[i],DC_TALK_ON,&v));
    puts("Manual talk wire OK");return 0;
}
