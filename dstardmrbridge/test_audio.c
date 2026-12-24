#include <stdio.h>
#include <string.h>
#include <math.h>
#include <stdlib.h>
#include "mbevocoder/mbevocoder.h"
#include "mbelib/mbelib.h"
#include "ambe.h"

#define NF 120
static void voice(short*pcm,int off){
    for(int i=0;i<160;i++){
        double t=(off+i)/8000.0;
        double s=0.55*sin(2*M_PI*120*t)+0.25*sin(2*M_PI*240*t)
                +0.2*sin(2*M_PI*700*t)+0.12*sin(2*M_PI*1300*t);
        pcm[i]=(short)(9000*s*(0.6+0.4*sin(2*M_PI*3.2*t)));
    }
}
int main(void){
    mbe_encoder *eds=mbe_encoderCreate(MBE_RATE_AMBE3600x2400,NULL);
    mbe_encoder *edm=mbe_encoderCreate(MBE_RATE_AMBE3600x2450,NULL);
    mbe_transcoder *t=mbe_transcoderCreate(MBE_RATE_AMBE3600x2400,MBE_RATE_AMBE3600x2450);
    mbe_parms *a1=calloc(1,sizeof(mbe_parms)),*a2=calloc(1,sizeof(mbe_parms)),*a3=calloc(1,sizeof(mbe_parms));
    mbe_parms *b1=calloc(1,sizeof(mbe_parms)),*b2=calloc(1,sizeof(mbe_parms)),*b3=calloc(1,sizeof(mbe_parms));
    static short nat[NF*160], tr[NF*160];
    short pcm[160];

    for(int f=0;f<NF;f++){
        voice(pcm,f*160);
        char bits[160], f1[4][24], f2[4][24], d[49], d2[49], dn[49];
        int e1=0,e2=0; char es[64]={0};

        memset(bits,0,sizeof bits); memset(f2,0,sizeof f2); memset(dn,0,sizeof dn);
        mbe_encoderEncode(edm,pcm,MBE_LAYOUT_DMR,bits);
        mbe_ambeFrameFromBits(MBE_LAYOUT_DMR,bits,f2);
        mbe1_processAmbe3600x2450Frame(nat+f*160,&e1,&e2,es,(char(*)[24])f2,dn,b1,b2,b3,3);

        memset(bits,0,sizeof bits); memset(f1,0,sizeof f1); memset(d,0,sizeof d);
        mbe_encoderEncode(eds,pcm,MBE_LAYOUT_DSTAR,bits);
        mbe_ambeFrameFromBits(MBE_LAYOUT_DSTAR,bits,f1);
        mbe_process_result r; memset(&r,0,sizeof r);
        mbe_decodeAmbe3600x2400Frame((const char(*)[24])f1,d,&r);
        mbe_transcoderProcess(t,d,d2);
        uint8_t cw[72]; ambe_encode_fmt((const uint8_t*)d2,cw,1);
        char b[72], fx[4][24];
        for(int i=0;i<72;i++) b[i]=(char)(cw[i]&1);
        mbe_ambeFrameFromBits(MBE_LAYOUT_DMR,b,fx);
        mbe1_processAmbe3600x2450Frame(tr+f*160,&e1,&e2,es,(char(*)[24])fx,d2,a1,a2,a3,3);
    }
    int n=NF*160; double best=-2; int bl=0;
    for(int lag=-400; lag<=400; lag+=1){
        double e1=0,e2=0,xc=0;
        for(int i=400;i<n-400;i++){
            int j=i+lag;
            e1+=(double)nat[i]*nat[i]; e2+=(double)tr[j]*tr[j]; xc+=(double)nat[i]*tr[j];
        }
        double c=xc/sqrt(e1*e2+1e-9);
        if(c>best){best=c;bl=lag;}
    }
    printf("beste Korrelation=%.3f bei Versatz %d Samples\n",best,bl);
    return 0;
}
