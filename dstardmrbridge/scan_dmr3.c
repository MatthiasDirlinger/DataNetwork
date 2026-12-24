#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "mbevocoder/mbevocoder.h"
#include "mbelib/mbelib.h"

static int LSBB, ARR;
static int bitof(const uint8_t *p,int i){
    int byte=i>>3, sh=LSBB?(i&7):(7-(i&7));
    if(byte<0||byte>=33) return 0;
    return (p[byte]>>sh)&1;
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
    for(int arr=0;arr<2;arr++)
    for(int lsb=0;lsb<2;lsb++){
        LSBB=lsb; ARR=arr;
        mbe_parms *c1=calloc(1,sizeof(mbe_parms)),*p1=calloc(1,sizeof(mbe_parms)),*e1=calloc(1,sizeof(mbe_parms));
        long errs=0; double rms=0; int frames=0;
        for(int k=0;k<n;k++){
            for(int w=0;w<3;w++){
                char bits[72], fr[4][24];
                for(int i=0;i<72;i++){
                    int b;
                    if(w==0) b=bitof(pkts[k], i);
                    else if(w==1) b = (ARR==0) ? (i<36?bitof(pkts[k],72+i):bitof(pkts[k],156+i-36))
                                               : bitof(pkts[k],72+i);
                    else b = (ARR==0) ? bitof(pkts[k],192+i) : bitof(pkts[k],144+i);
                    bits[i]=(char)b;
                }
                mbe_ambeFrameFromBits(MBE_LAYOUT_DMR, bits, fr);
                short pcm[160]; int x1=0,x2=0; char es[64]={0};
                mbe_process_result r; memset(&r,0,sizeof r);
                char d[49]; memset(d,0,sizeof d);
                mbe1_processAmbe3600x2450Frame(pcm,&x1,&x2,es,(char(*)[24])fr,d,c1,p1,e1,3);
                errs += x1 + x2;
                double s=0; for(int i=0;i<160;i++) s+=(double)pcm[i]*pcm[i];
                rms += sqrt(s/160); frames++;
            }
        }
        printf("arr=%d lsb=%d  Korrekturen je Rahmen=%.2f  RMS=%.0f\n",
               arr,lsb, frames?(double)errs/frames:0, frames?rms/frames:0);
        free(c1); free(p1); free(e1);
    }
    return 0;
}
