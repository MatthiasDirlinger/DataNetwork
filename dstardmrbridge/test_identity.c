#include <stdio.h>
#include <string.h>
#include <math.h>
#include "mbevocoder/mbevocoder.h"
#include "ambe.h"
int main(void){
    /* Gegenprobe: D-Star -> D-Star kopiert laut Doku die Rahmen unveraendert.
     * Bleibt das durch unsere 72-Bit-Verpackung erhalten, ist der Messaufbau ok. */
    mbe_encoder *e=mbe_encoderCreate(MBE_RATE_AMBE3600x2400,NULL);
    mbe_transcoder *t=mbe_transcoderCreate(MBE_RATE_AMBE3600x2400,MBE_RATE_AMBE3600x2400);
    short pcm[160]; int same=0,tot=0;
    for(int f=0;f<20;f++){
        for(int i=0;i<160;i++){ double x=(f*160+i)/8000.0;
            pcm[i]=(short)(9000*(0.6*sin(2*M_PI*120*x)+0.3*sin(2*M_PI*700*x))); }
        char bits[160], fr[4][24], d[49], d2[49];
        memset(bits,0,sizeof bits); memset(fr,0,sizeof fr);
        mbe_encoderEncode(e,pcm,MBE_LAYOUT_DSTAR,bits);
        mbe_ambeFrameFromBits(MBE_LAYOUT_DSTAR,bits,fr);
        mbe_process_result r; memset(&r,0,sizeof r);
        mbe_decodeAmbe3600x2400Frame((const char(*)[24])fr,d,&r);
        mbe_transcoderProcess(t,d,d2);
        for(int i=0;i<49;i++){ tot++; if(d[i]==d2[i]) same++; }
        /* und durch unsere Verpackung */
        uint8_t cw[72], back[49]; ambe_encode_fmt((const uint8_t*)d2,cw,1);
        ambe_decode_fmt(cw,back,1,NULL,NULL);
        for(int i=0;i<49;i++) if(back[i]!=(uint8_t)(d2[i]&1)){ printf("Verpackung weicht ab\n"); return 1; }
    }
    printf("D-Star->D-Star: %d/%d Bit identisch\n", same, tot);
    return 0;
}
