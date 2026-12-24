#include <stdio.h>
#include <string.h>
#include <math.h>
#include "mbevocoder/mbevocoder.h"
#include "ambe.h"

int main(void){
    mbe_encoder *e1=mbe_encoderCreate(MBE_RATE_AMBE3600x2450,NULL);  /* Parms */
    mbe_encoder *e2=mbe_encoderCreate(MBE_RATE_AMBE3600x2450,NULL);  /* Frame-Bits */
    short pcm[160]; int total=0,diff=0,frames=0;
    for(int f=0;f<30;f++){
        for(int i=0;i<160;i++){
            double x=(f*160+i)/8000.0;
            pcm[i]=(short)(9000*(0.6*sin(2*M_PI*300*x)+0.3*sin(2*M_PI*900*x)));
        }
        char d[64]; memset(d,0,sizeof d); int nb=0;
        if(mbe_encoderEncodeParms(e1,pcm,d,&nb)!=0) continue;
        char bits_lib[160]; memset(bits_lib,0,sizeof bits_lib);
        mbe_encoderEncode(e2,pcm,MBE_LAYOUT_DMR,bits_lib);

        uint8_t net49[49], ours[72];
        for(int i=0;i<49;i++) net49[i]=(uint8_t)(d[i]&1);
        ambe_encode_fmt(net49,ours,1);

        for(int i=0;i<72;i++){ total++; if(ours[i]!=(uint8_t)(bits_lib[i]&1)) diff++; }
        frames++;
    }
    printf("Rahmen=%d  Bits=%d  abweichend=%d (%.1f%%)\n", frames,total,diff,total?100.0*diff/total:0);
    return 0;
}
