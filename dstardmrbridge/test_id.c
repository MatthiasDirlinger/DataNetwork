#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include "mbevocoder/mbevocoder.h"
#include "mbelib/mbelib.h"

int main(void){
    /* D-Star -> D-Star: der Transcoder muss die Rahmen unveraendert lassen.
     * Bleibt der Pegel erhalten, ist der Transcoder in Ordnung und der
     * Fehler liegt beim Verpacken. */
    mbe_encoder *e=mbe_encoderCreate(MBE_RATE_AMBE3600x2400,NULL);
    mbe_transcoder *t=mbe_transcoderCreate(MBE_RATE_AMBE3600x2400,MBE_RATE_AMBE3600x2400);
    mbe_parms *c1=calloc(1,sizeof(mbe_parms)),*p1=calloc(1,sizeof(mbe_parms)),*e1=calloc(1,sizeof(mbe_parms));
    mbe_parms *c2=calloc(1,sizeof(mbe_parms)),*p2=calloc(1,sizeof(mbe_parms)),*e2=calloc(1,sizeof(mbe_parms));
    short pcm[160], out1[160], out2[160];
    double s1=0,s2=0; int n=0;
    for(int f=0;f<40;f++){
        for(int i=0;i<160;i++){
            double x=(f*160+i)/8000.0;
            pcm[i]=(short)(9000*(0.6*sin(2*M_PI*440*x)+0.3*sin(2*M_PI*880*x)));
        }
        char bits[160], d[49], d2[49];
        memset(bits,0,sizeof bits);
        if(mbe_encoderEncode(e,pcm,MBE_LAYOUT_DSTAR,bits)!=0) continue;
        char fr[4][24];
        mbe_ambeFrameFromBits(MBE_LAYOUT_DSTAR,bits,fr);
        mbe_process_result r; memset(&r,0,sizeof r);
        mbe_decodeAmbe3600x2400Frame((const char(*)[24])fr,d,&r);
        mbe_transcoderProcess(t,d,d2);
        int x1=0,x2=0; char es[64]={0};
        mbe1_processAmbe2400Data(out1,&x1,&x2,es,d,c1,p1,e1,3);
        mbe1_processAmbe2400Data(out2,&x1,&x2,es,d2,c2,p2,e2,3);
        for(int i=0;i<160;i++){ s1+=(double)out1[i]*out1[i]; s2+=(double)out2[i]*out2[i]; n++; }
    }
    printf("original RMS=%.0f   nach Transcode RMS=%.0f\n", sqrt(s1/n), sqrt(s2/n));
    return 0;
}
