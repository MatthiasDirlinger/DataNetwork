#include <stdio.h>
#include <string.h>
#include <math.h>
#include "mbevocoder/mbevocoder.h"
#include "ambe.h"

static int check(mbe_rate rate, mbe_layout lay, int mototr, const char*name){
    mbe_encoder *e = mbe_encoderCreate(rate, NULL);
    short pcm[160];
    int total=0, frames=0;
    for(int f=0; f<20; f++){
        for(int i=0;i<160;i++){
            double t=(f*160+i)/8000.0;
            pcm[i]=(short)(9000*(0.6*sin(2*M_PI*120*t)+0.3*sin(2*M_PI*720*t)));
        }
        char bits[160], fr[4][24], d[49];
        memset(bits,0,sizeof bits); memset(fr,0,sizeof fr); memset(d,0,sizeof d);
        if(mbe_encoderEncode(e,pcm,lay,bits)!=0) continue;
        mbe_ambeFrameFromBits(lay,bits,fr);
        mbe_process_result res; memset(&res,0,sizeof res);
        if(rate==MBE_RATE_AMBE3600x2400) mbe_decodeAmbe3600x2400Frame((const char(*)[24])fr,d,&res);
        else                             mbe_decodeAmbe3600x2450Frame((const char(*)[24])fr,d,&res);

        uint8_t b72[72], net49[49];
        for(int i=0;i<72;i++) b72[i]=(uint8_t)(bits[i]&1);
        ambe_decode_fmt(b72,net49,mototr,NULL,NULL);
        for(int i=0;i<49;i++){ total++; if(net49[i]!=(uint8_t)(d[i]&1)) frames+=(0); }
        /* pro Rahmen zaehlen */
        int diff=0; for(int i=0;i<49;i++) if(net49[i]!=(uint8_t)(d[i]&1)) diff++;
        if(f==0) printf("%s: erster Rahmen %d/49 abweichend\n", name, diff);
        else if(f==19) printf("%s: letzter Rahmen %d/49 abweichend\n", name, diff);
    }
    mbe_encoderDestroy(e);
    return 0;
}
int main(void){
    check(MBE_RATE_AMBE3600x2400, MBE_LAYOUT_DSTAR, 0, "D-Star DVSI34");
    check(MBE_RATE_AMBE3600x2450, MBE_LAYOUT_DMR,   1, "DMR    MOTOTR ");
    return 0;
}
