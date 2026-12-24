#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "mbevocoder/mbevocoder.h"
#include "mbelib/mbelib.h"
#include "ambe.h"

static int bg(const uint8_t*p,int i,int lsb){ return lsb?((p[i>>3]>>(i&7))&1):((p[i>>3]>>(7-(i&7)))&1); }

static double score(const uint8_t*p,int lsb,int bitoff,int byteoff){
    mbe_transcoder *t=mbe_transcoderCreate(MBE_RATE_AMBE3600x2450,MBE_RATE_AMBE3600x2400);
    mbe_parms *a=calloc(1,sizeof(mbe_parms)),*b=calloc(1,sizeof(mbe_parms)),*c1=calloc(1,sizeof(mbe_parms));
    uint8_t buf[40];
    memset(buf,0,sizeof buf);
    memcpy(buf, p+byteoff, 33-byteoff);
    double best=0;
    for(int k=0;k<3;k++){
        uint8_t cw[72]; uint8_t in49[49], out49[49];
        for(int i=0;i<72;i++){
            if(k==0) cw[i]=(uint8_t)bg(buf,bitoff+i,lsb);
            else if(k==1) cw[i]=(uint8_t)(i<36?bg(buf,bitoff+72+i,lsb):bg(buf,bitoff+156+(i-36),lsb));
            else cw[i]=(uint8_t)bg(buf,bitoff+192+i,lsb);
        }
        ambe_decode_fmt(cw,in49,1,NULL,NULL);
        mbe_transcoderProcess(t,(char*)in49,(char*)out49);
        short pcm[160]; int x1=0,x2=0; char es[64]={0};
        mbe1_processAmbe2400Data(pcm,&x1,&x2,es,(char*)out49,a,b,c1,3);
        double s=0; for(int i=0;i<160;i++) s+=(double)pcm[i]*pcm[i];
        s=sqrt(s/160); if(s>best) best=s;
    }
    mbe_transcoderDestroy(t); free(a); free(b); free(c1);
    return best;
}

int main(int argc,char**argv){
    FILE *f=fopen(argv[1],"r"); if(!f) return 1;
    char line[512]; uint8_t p[33]; int got=0;
    while(fgets(line,sizeof line,f)){
        char *q=strstr(line,"nutz="); if(!q) continue; q+=5;
        for(int i=0;i<33;i++){unsigned v; if(sscanf(q+i*2,"%2x",&v)!=1) return 1; p[i]=(uint8_t)v;}
        got=1; break;
    }
    if(!got){printf("keine Daten\n");return 1;}
    double best=0; int bm=0,bo=0,bb=0;
    for(int lsb=0;lsb<2;lsb++)
      for(int off=0;off<8;off++)
        for(int bo=0;bo<3;bo++){
            double s=score(p,lsb,off,bo);
            if(s>best){best=s;bm=lsb;bo=off;bb=bo;}
        }
    printf("beste Variante: lsb=%d bitoff=%d byteoff=%d  RMS=%.0f\n",bm,bo,bb,best);
    printf("Vergleich msb/off0/byte0: RMS=%.0f\n", score(p,0,0,0));
    return 0;
}
