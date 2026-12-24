#include <stdio.h>
#include <string.h>
#include <math.h>
#include "mbevocoder/mbevocoder.h"
#include "ambe.h"

int main(void){
    mbe_transcoder *t = mbe_transcoderCreate(MBE_RATE_AMBE3600x2400, MBE_RATE_AMBE3600x2450);
    mbe_transcoder *r = mbe_transcoderCreate(MBE_RATE_AMBE3600x2450, MBE_RATE_AMBE3600x2400);
    mbe_encoder *enc = mbe_encoderCreate(MBE_RATE_AMBE3600x2400, NULL);
    if(!t||!r||!enc){ printf("Init fehlgeschlagen\n"); return 1; }

    short pcm[160]; int voice=0,rep=0,tone=0; int changed=0, total=0;
    for(int f=0; f<100; f++){
        for(int i=0;i<160;i++){
            double x=(f*160+i)/8000.0;
            pcm[i]=(short)(9000*(0.6*sin(2*M_PI*120*x)+0.3*sin(2*M_PI*720*x))
                           *(0.55+0.45*sin(2*M_PI*3.5*x)));
        }
        char d[64]; memset(d,0,sizeof d); int b=0;
        if(mbe_encoderEncodeParms(enc,pcm,d,&b)!=0) continue;
        uint8_t in49[49],out49[49];
        for(int i=0;i<49;i++) in49[i]=(uint8_t)(d[i]&1);

        int st=mbe_transcoderProcess(t,(char*)in49,(char*)out49);
        if(st==MBE_TRANSCODE_VOICE) voice++; else if(st==MBE_TRANSCODE_TONE) tone++; else rep++;
        for(int i=0;i<49;i++){ total++; if(in49[i]!=out49[i]) changed++; }

        /* Rueckweg, damit beide Richtungen laufen */
        uint8_t back49[49];
        mbe_transcoderProcess(r,(char*)out49,(char*)back49);

        /* 72-Bit-Pfad wie in der Bruecke */
        uint8_t cw[72]; ambe_encode_fmt(out49,cw,1);
        uint8_t net49[49]; ambe_decode_fmt(cw,net49,1,NULL,NULL);
        if(memcmp(net49,out49,49)!=0) printf("Layout-Fehler in Frame %d\n", f);
    }
    printf("voice=%d tone=%d repeat=%d  geaenderte Bits=%d/%d (%.1f%%)\n",
           voice,tone,rep,changed,total,100.0*changed/total);
    return 0;
}
