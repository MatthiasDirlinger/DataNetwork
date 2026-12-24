#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "mbevocoder/mbevocoder.h"
#include "mbelib/mbelib.h"
#include "ambe.h"

static int lsb=0;
static int bit_get(const uint8_t *b,int i){ return lsb?((b[i>>3]>>(i&7))&1):((b[i>>3]>>(7-(i&7)))&1); }

int main(int argc,char**argv){
    if(argc>2 && !strcmp(argv[2],"lsb")) lsb=1;
    FILE *f=fopen(argv[1],"r");
    if(!f){perror("datei");return 1;}
    char line[512];
    mbe_transcoder *t=mbe_transcoderCreate(MBE_RATE_AMBE3600x2450,MBE_RATE_AMBE3600x2400);
    mbe_parms *c1=calloc(1,sizeof(mbe_parms)),*p1=calloc(1,sizeof(mbe_parms)),*e1=calloc(1,sizeof(mbe_parms));
    int n=0; double best=0; double last=0;
    mbe_parms *c2=calloc(1,sizeof(mbe_parms)),*p2=calloc(1,sizeof(mbe_parms)),*e2=calloc(1,sizeof(mbe_parms));
    while(fgets(line,sizeof line,f)){
        char *q=strstr(line,"nutz=");
        if(!q) continue; q+=5;
        uint8_t p[33];
        for(int i=0;i<33;i++){unsigned v; if(sscanf(q+i*2,"%2x",&v)!=1) return 1; p[i]=(uint8_t)v;}
        uint8_t cw[3][72], net49[49], out49[49];
        for(int i=0;i<72;i++) cw[0][i]=(uint8_t)bit_get(p,i);
        for(int i=0;i<36;i++){ cw[1][i]=(uint8_t)bit_get(p,72+i); cw[1][36+i]=(uint8_t)bit_get(p,156+i); }
        for(int i=0;i<72;i++) cw[2][i]=(uint8_t)bit_get(p,192+i);
        for(int k=0;k<3;k++){
            ambe_decode_fmt(cw[k],net49,1,NULL,NULL);
            mbe_transcoderProcess(t,(char*)net49,(char*)out49);
            double e=0; int nz=0;
            for(int i=0;i<49;i++){ if(out49[i]) nz++; }
            e=nz/49.0;
            if(e>best) best=e;
            last=e;
            /* Audiopegel messen */
            uint8_t b72[72]; char bits[72], fr[4][24]; short pcm[160]; char dd[49];
            memset(dd,0,sizeof dd);
            /* Pegel direkt aus den transkodierten Parametern */
            {
                short pk[160]; int y1=0,y2=0; char es2[64]={0};
                mbe1_processAmbe2400Data(pk,&y1,&y2,es2,(char*)out49,c2,p2,e2,3);
                double sg2=0; for(int i=0;i<160;i++) sg2+=(double)pk[i]*pk[i];
                if(n==0) printf("  Transcode-Parameter RMS=%.0f\n", sqrt(sg2/160));
            }
            mbe_encodeAmbe3600x2400Frame((const char*)out49, fr);
            mbe_ambeFrameToBits(MBE_LAYOUT_DSTAR, (const char (*)[24])fr, bits);
            int x1=0,x2=0; char es[64]={0};
            mbe1_processAmbe3600x2400Frame(pcm,&x1,&x2,es,(char(*)[24])fr,dd,c2,p2,e2,3);
            double sg=0; for(int i=0;i<160;i++) sg+=(double)pcm[i]*pcm[i];
            if(n==0) printf("  erster Rahmen RMS=%.0f\n", sqrt(sg/160));
        }
        n++;
    }
    printf("Bursts=%d  max Anteil gesetzter Bits=%.2f  letzter=%.2f\n",n,best,last);
    return 0;
}
