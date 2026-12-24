#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include "mbevocoder/mbevocoder.h"
#include "mbelib/mbelib.h"
#include "ambe.h"

int main(void){
    mbe_encoder *e=mbe_encoderCreate(MBE_RATE_AMBE3600x2450,NULL);
    mbe_transcoder *t=mbe_transcoderCreate(MBE_RATE_AMBE3600x2450,MBE_RATE_AMBE3600x2400);
    mbe_parms *c1=calloc(1,sizeof(mbe_parms)),*p1=calloc(1,sizeof(mbe_parms)),*e1=calloc(1,sizeof(mbe_parms));
    mbe_parms *c2=calloc(1,sizeof(mbe_parms)),*p2=calloc(1,sizeof(mbe_parms)),*e2=calloc(1,sizeof(mbe_parms));
    short pcm[160], out[160];
    double ein=0,eout=0; int n=0,frames=0;

    for (int f=0; f<60; f++){
        for (int i=0;i<160;i++){
            double x=(f*160+i)/8000.0;
            pcm[i]=(short)(9000*(0.6*sin(2*M_PI*440*x)+0.3*sin(2*M_PI*880*x)));
        }
        char bits[160], fr[4][24], d[49], d2[49];
        memset(bits,0,sizeof bits);
        if (mbe_encoderEncode(e,pcm,MBE_LAYOUT_DMR,bits)!=0) continue;

        /* so wie die Bruecke: DMR-Rahmen -> 49 Bit (MOTOTR) */
        uint8_t b72[72], net49[49], out49[49];
        for (int i=0;i<72;i++) b72[i]=(uint8_t)(bits[i]&1);
        ambe_decode_fmt(b72, net49, 1, NULL, NULL);

        int st = mbe_transcoderProcess(t,(char*)net49,(char*)out49);
        (void)st;

        /* zurueck nach D-Star und dekodieren */
        ambe_encode_fmt(out49, b72, 0);
        char b[72];
        for (int i=0;i<72;i++) b[i]=(char)(b72[i]&1);
        mbe_ambeFrameFromBits(MBE_LAYOUT_DSTAR,b,fr);
        int x1=0,x2=0; char es[64]={0};
        mbe1_processAmbe3600x2400Frame(out,&x1,&x2,es,(char(*)[24])fr,d,c1,p1,e1,3);
        mbe1_processAmbe3600x2450Frame(out,&x1,&x2,es,(char(*)[24])fr,d2,c2,p2,e2,3);

        for(int i=0;i<160;i++){ ein+=(double)pcm[i]*pcm[i]; eout+=(double)out[i]*out[i]; n++; }
        frames++;
    }
    printf("Rahmen=%d  Eingang RMS=%.0f  Ausgang RMS=%.0f\n",
           frames, sqrt(ein/n), sqrt(eout/n));
    return 0;
}
