#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "mbevocoder/mbevocoder.h"
#include "mbelib/mbelib.h"
#include "ipscvoice.h"

int main(int argc,char**argv){
    FILE *f=fopen(argv[1],"r"); if(!f){perror("datei");return 1;}
    char line[512];
    mbe_transcoder *t=mbe_transcoderCreate(MBE_RATE_AMBE3600x2450,MBE_RATE_AMBE3600x2400);
    mbe_parms *c1=calloc(1,sizeof(mbe_parms)),*p1=calloc(1,sizeof(mbe_parms)),*e1=calloc(1,sizeof(mbe_parms));
    int n=0;
    while(fgets(line,sizeof line,f)){
        char *q=strstr(line,"nutz="); if(!q) continue; q+=5;
        uint8_t p[33];
        for(int i=0;i<33;i++){unsigned v; if(sscanf(q+i*2,"%2x",&v)!=1) return 1; p[i]=(uint8_t)v;}
        uint8_t ipsc[20];
        dmr_payload_to_ipsc(p, ipsc);
        printf("Burst %d ipsc20=", n);
        for(int i=0;i<20;i++) printf("%02x", ipsc[i]);
        printf("\n");
        n++;
    }
    (void)t;(void)c1;(void)p1;(void)e1;
    return 0;
}
