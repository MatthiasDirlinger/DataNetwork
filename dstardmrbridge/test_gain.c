#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include "mbevocoder/mbevocoder.h"
#include "mbelib/mbelib.h"

int main(void){
    mbe_encoder *e=mbe_encoderCreate(MBE_RATE_AMBE3600x2450,NULL);
    mbe_transcoder *t=mbe_transcoderCreate(MBE_RATE_AMBE3600x2450,MBE_RATE_AMBE3600x2400);
    mbe_parms *a1=calloc(1,sizeof(mbe_parms)),*a2=calloc(1,sizeof(mbe_parms)),*a3=calloc(1,sizeof(mbe_parms));
    mbe_parms *b1=calloc(1,sizeof(mbe_parms)),*b2=calloc(1,sizeof(mbe_parms)),*b3=calloc(1,sizeof(mbe_parms));
    short pcm[160], o2450[160], o2400[160];
    double s1=0,s2=0; int n=0;
    for(int f=0;f<40;f++){
        for(int i=0;i<160;i++){
            double x=(f*160+i)/8000.0;
            pcm[i]=(short)(9000*(0.6*sin(2*M_PI*440*x)+0.3*sin(2*M_PI*880*x)));
        }
        char bits[160], d[49], d2[49], fr[4][24];
        memset(bits,0,sizeof bits);
        if(mbe_encoderEncode(e,pcm,MBE_LAYOUT_DMR,bits)!=0) continue;
        mbe_ambeFrameFromBits(MBE_LAYOUT_DMR,bits,fr);
        mbe_process_result r; memset(&r,0,sizeof r);
        mbe_decodeAmbe3600x2450Frame((const char(*)[24])fr,d,&r);
        mbe_transcoderProcess(t,d,d2);
        int x1=0,x2=0; char es[64]={0};
        mbe1_processAmbe2450Data(o2450,&x1,&x2,es,d,a1,a2,a3,3);
        mbe1_processAmbe2400Data(o2400,&x1,&x2,es,d2,b1,b2,b3,3);
        for(int i=0;i<160;i++){ s1+=(double)o2450[i]*o2450[i]; s2+=(double)o2400[i]*o2400[i]; n++; }
    }
    printf("DMR-Original RMS=%.0f   nach D-Star-Transcode RMS=%.0f\n", sqrt(s1/n), sqrt(s2/n));
    return 0;
}
