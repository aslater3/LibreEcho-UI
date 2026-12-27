#include "tts_level.h"
#include <stdio.h>
#include <assert.h>
#include <stdlib.h>
static int16_t p[96000];
int main(void) {
    assert(tts_level(p,48000)==1);
    for (int j=0;j<3;j++) {
        double a=j==0?1300:j==1?2900:4200;
        for(int i=0;i<48000;i++) p[2*i]=p[2*i+1]=(int16_t)(a*sin(i*0.130899694));
        double gain=tts_level(p,48000);
        assert(gain>0.50 && gain<2);
        double rms=0;
        for(int i=0;i<48000;i++) {
            assert(p[2*i]==p[2*i+1]);
            rms+=(double)p[2*i]*p[2*i];
        }
        double level=10*log10(2*rms/48000/32768/32768);
        assert(fabs(level+23)<0.25);
    }
    p[0]=p[1]=INT16_MIN;
    tts_level(p,48000);
    for(int i=0;i<96000;i++) assert(abs(p[i])<=26028);
    p[0]=p[1]=INT16_MIN;tts_level(p,1);assert(p[0]==-26028);
    puts("sentence gain, silent input, duplicated channels, peak ceiling: ok");
}
