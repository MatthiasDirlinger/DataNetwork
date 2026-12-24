#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "mbevocoder/mbevocoder.h"
#include "mbelib/mbelib.h"
#include "ambe.h"

static int bg(const uint8_t *p, int i, int lsb){
    int byte=(i>>3); int sh=lsb?(i&7):(7-(i&7));
    if(byte<0||byte>=33) return 0;
    return (p[byte]>>sh)&1;
}
int main(int argc,char**argv){
    FILE *f=fopen(argv[1],"r"); if(!f) return 1;
    static uint8_t pkts[200][33]; int n=0; char line[512];
    while(fgets(line,sizeof line,f) && n<200){
        char *q=strstr(line,"nutz="); if(!q) continue; q+=5; int ok=1;
        for(int i=0;i<33;i++){unsigned v; if(sscanf(q+i*2,"%2x",&v)!=1){ok=0;break;} pkts[n][i]=(uint8_t)v;}
        if(ok) n++;
    }
    fclose(f);
    const char *label[2]={"msb seq","lsb seq"};
    for(int lsb=0;lsb<2;lsb++){
        int corr=0, frames=0; double rms_sum=0, zc_sum=0;
        mbe_transcoder *t=mbe_transcoderCreate(MBE_RATE_AMBE3600x2450,MBE_RATE_AMBE3600x2400);
        mbe_parms *a=calloc(1,sizeof(mbe_parms)),*b=calloc(1,sizeof(mbe_parms)),*c1=calloc(1,sizeof(mbe_parms));
        for(int k=0;k<n;k++){
            for(int w=0;w<3;w++){
                uint8_t cw[72], in49[49], out49[49]; int ea=0,eb=0;
                for(int i=0;i<72;i++) cw[i]=(uint8_t)bg(pkts[k], w*72+i, lsb);
                ambe_decode_fmt(cw,in49,1,&ea,&eb);
                corr += ea + eb;
                mbe_transcoderProcess(t,(char*)in49,(char*)out49);
                short pcm[160]; int e1=0,e2=0; char es[64]={0};
                mbe1_processAmbe2400Data(pcm,&e1,&e2,es,(char*)out49,a,b,c1,3);
                double s=0; for(int i=0;i<160;i++) s+=(double)pcm[i]*pcm[i];
                rms_sum+=sqrt(s/160);
                int zc=0; for(int i=1;i<160;i++) if((pcm[i-1]<0)!=(pcm[i]<0)) zc++;
                zc_sum += (double)zc/160.0;
                frames++;
            }
        }
        printf("%-8s Korrekturen=%d  RMS=%.0f  Nulldurchgaenge=%.3f\n",
               label[lsb], corr, frames?rms_sum/frames:0, frames?zc_sum/frames:0);
        mbe_transcoderDestroy(t); free(a); free(b); free(c1);
    }
    return 0;
}
