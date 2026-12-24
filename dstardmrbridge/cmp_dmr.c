#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "mbevocoder/mbevocoder.h"
#include "mbelib/mbelib.h"
#include "ambe.h"

static int bitof(const uint8_t *p,int i){ return (p[i>>3]>>(7-(i&7)))&1; }

int main(int argc,char**argv){
    FILE *f=fopen(argv[1],"r"); if(!f) return 1;
    static uint8_t pkts[200][33]; int n=0; char line[512];
    while(fgets(line,sizeof line,f)&&n<200){
        char *q=strstr(line,"nutz="); if(!q) continue; q+=5; int ok=1;
        for(int i=0;i<33;i++){unsigned v; if(sscanf(q+i*2,"%2x",&v)!=1){ok=0;break;} pkts[n][i]=(uint8_t)v;}
        if(ok) n++;
    }
    fclose(f);
    int total=0, diff=0;
    for(int k=0;k<n;k++){
        for(int w=0;w<3;w++){
            uint8_t cw[72]; char bits[72], fr[4][24], dlib[49]; uint8_t dours[49];
            for(int i=0;i<72;i++){
                int b;
                if(w==0) b=bitof(pkts[k],i);
                else if(w==1) b=(i<36?bitof(pkts[k],72+i):bitof(pkts[k],156+i-36));
                else b=bitof(pkts[k],192+i);
                cw[i]=(uint8_t)b; bits[i]=(char)b;
            }
            mbe_ambeFrameFromBits(MBE_LAYOUT_DMR,bits,fr);
            mbe_process_result r; memset(&r,0,sizeof r);
            mbe_decodeAmbe3600x2450Frame((const char(*)[24])fr,dlib,&r);
            ambe_decode_fmt(cw,dours,1,NULL,NULL);
            for(int i=0;i<49;i++){ total++; if(dours[i]!=(uint8_t)(dlib[i]&1)) diff++; }
        }
    }
    printf("Rahmen=%d  Bits verglichen=%d  abweichend=%d (%.1f%%)\n",
           n*3, total, diff, total?100.0*diff/total:0);
    return 0;
}
