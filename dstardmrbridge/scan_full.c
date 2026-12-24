#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "mbevocoder/mbevocoder.h"
#include "mbelib/mbelib.h"
#include "ambe.h"

static int bitof(const uint8_t *p,int i){ return (p[i>>3]>>(7-(i&7)))&1; }
static void ds_bit_set(uint8_t *buf,int bit,int v){
    if(v) buf[bit>>3]|=(uint8_t)(1u<<(bit&7)); else buf[bit>>3]&=(uint8_t)~(1u<<(bit&7));
}
int main(int argc,char**argv){
    FILE *f=fopen(argv[1],"r"); if(!f) return 1;
    static uint8_t pkts[200][33]; int n=0; char line[512];
    while(fgets(line,sizeof line,f)&&n<200){
        char *q=strstr(line,"nutz="); if(!q) continue; q+=5; int ok=1;
        for(int i=0;i<33;i++){unsigned v; if(sscanf(q+i*2,"%2x",&v)!=1){ok=0;break;} pkts[n][i]=(uint8_t)v;}
        if(ok) n++;
    }
    fclose(f);

    mbe_transcoder *t=mbe_transcoderCreate(MBE_RATE_AMBE3600x2450,MBE_RATE_AMBE3600x2400);
    mbe_parms *a=calloc(1,sizeof(mbe_parms)),*b=calloc(1,sizeof(mbe_parms)),*c1=calloc(1,sizeof(mbe_parms));
    double rms_sum=0; int frames=0;

    for(int k=0;k<n;k++){
        for(int w=0;w<3;w++){
            uint8_t cw[72], in49[49], out49[49];
            for(int i=0;i<72;i++){
                int bb;
                if(w==0) bb=bitof(pkts[k],i);
                else if(w==1) bb=(i<36?bitof(pkts[k],72+i):bitof(pkts[k],156+i-36));
                else bb=bitof(pkts[k],192+i);
                cw[i]=(uint8_t)bb;
            }
            ambe_decode_fmt(cw,in49,1,NULL,NULL);
            mbe_transcoderProcess(t,(char*)in49,(char*)out49);

            /* so wie die Bruecke: D-Star-Rahmen bauen und LSB packen */
            char fr[4][24], bits[72];
            mbe_encodeAmbe3600x2400Frame((const char*)out49, fr);
            mbe_ambeFrameToBits(MBE_LAYOUT_DSTAR,(const char(*)[24])fr,bits);
            uint8_t frame12[12]; memset(frame12,0,sizeof frame12);
            for(int i=0;i<72;i++) ds_bit_set(frame12,i,bits[i]&1);

            /* zurueck dekodieren wie ein Empfaenger */
            char bits2[72], fr2[4][24], d2[49];
            for(int i=0;i<72;i++) bits2[i]=(char)((frame12[i>>3]>>(i&7))&1);
            mbe_ambeFrameFromBits(MBE_LAYOUT_DSTAR,bits2,fr2);
            short pcm[160]; int e1=0,e2=0; char es[64]={0};
            memset(d2,0,sizeof d2);
            mbe1_processAmbe3600x2400Frame(pcm,&e1,&e2,es,(char(*)[24])fr2,d2,a,b,c1,3);
            double s=0; for(int i=0;i<160;i++) s+=(double)pcm[i]*pcm[i];
            rms_sum+=sqrt(s/160); frames++;
        }
    }
    printf("Brueckenweg mit echten Bursts: %d Rahmen, mittlere RMS=%.0f\n", frames, frames?rms_sum/frames:0);
    return 0;
}
