#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "mbevocoder/mbevocoder.h"
#include "mbelib/mbelib.h"
#include "ambe.h"

static int LSB, BOFF, BYTEOFF, ARRANGEMENT;
static int bg(const uint8_t *p, int i){
    int b=i+BOFF; int byte=BYTEOFF+(b>>3); int sh=LSB?(b&7):(7-(b&7));
    if(byte<0||byte>=33) return 0;
    return (p[byte]>>sh)&1;
}
static double score(const uint8_t *p, mbe_transcoder *t,
                    mbe_parms *a,mbe_parms *b,mbe_parms *c1){
    double total=0; int frames=0;
    for(int k=0;k<3;k++){
        uint8_t cw[72]; uint8_t in49[49], out49[49];
        for(int i=0;i<72;i++){
            if(k==0) cw[i]=(uint8_t)bg(p,i);
            else if(k==1){
                if(ARRANGEMENT==0) cw[i]=(uint8_t)(i<36?bg(p,72+i):bg(p,156+(i-36)));
                else                cw[i]=(uint8_t)bg(p,72+i);
            } else {
                if(ARRANGEMENT==0) cw[i]=(uint8_t)bg(p,192+i);
                else                cw[i]=(uint8_t)bg(p,144+i);
            }
        }
        ambe_decode_fmt(cw,in49,1,NULL,NULL);
        mbe_transcoderProcess(t,(char*)in49,(char*)out49);
        short pcm[160]; int e1=0,e2=0; char es[64]={0};
        mbe1_processAmbe2400Data(pcm,&e1,&e2,es,(char*)out49,a,b,c1,3);
        double s=0; for(int i=0;i<160;i++) s+=(double)pcm[i]*pcm[i];
        total+=sqrt(s/160); frames++;
    }
    return frames? total/frames : 0;
}

int main(int argc,char**argv){
    FILE *f=fopen(argv[1],"r"); if(!f){perror("datei");return 1;}
    static uint8_t pkts[200][33]; int n=0;
    char line[512];
    while(fgets(line,sizeof line,f) && n<200){
        char *q=strstr(line,"nutz="); if(!q) continue; q+=5;
        int ok=1;
        for(int i=0;i<33;i++){unsigned v; if(sscanf(q+i*2,"%2x",&v)!=1){ok=0;break;} pkts[n][i]=(uint8_t)v;}
        if(ok) n++;
    }
    fclose(f);
    printf("Bursts geladen: %d\n", n);

    double best=-1; int bL=0,bO=0,bB=0,bA=0;
    for(int arr=0;arr<2;arr++)
    for(int lsb=0;lsb<2;lsb++)
    for(int off=0;off<8;off++)
    for(int bo=0;bo<3;bo++){
        LSB=lsb; BOFF=off; BYTEOFF=bo; ARRANGEMENT=arr;
        mbe_transcoder *t=mbe_transcoderCreate(MBE_RATE_AMBE3600x2450,MBE_RATE_AMBE3600x2400);
        mbe_parms *a=calloc(1,sizeof(mbe_parms)),*b=calloc(1,sizeof(mbe_parms)),*c1=calloc(1,sizeof(mbe_parms));
        double sum=0;
        for(int i=0;i<n;i++) sum+=score(pkts[i],t,a,b,c1);
        sum/=n;
        mbe_transcoderDestroy(t); free(a); free(b); free(c1);
        if(sum>best){best=sum;bL=lsb;bO=off;bB=bo;bA=arr;}
    }
    printf("beste Variante: arrangement=%d lsb=%d bitoff=%d byteoff=%d  mittlere RMS=%.0f\n",
           bA,bL,bO,bB,best);
    return 0;
}
