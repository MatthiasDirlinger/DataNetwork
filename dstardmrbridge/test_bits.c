#include <stdio.h>
#include <string.h>
#include <math.h>
#include "mbevocoder/mbevocoder.h"
int main(void){
    mbe_rate r[]={MBE_RATE_AMBE3600x2400,MBE_RATE_AMBE3600x2450,MBE_RATE_AMBE2450,MBE_RATE_IMBE7200x4400};
    const char*n[]={"2400","3600x2450","2450","imbe"};
    for(int k=0;k<4;k++){
        mbe_encoder*e=mbe_encoderCreate(r[k],NULL);
        printf("%-10s parmBits(rate)=%d  ", n[k], mbe_encoderParmBits(r[k]));
        short pcm[160];
        for(int i=0;i<160;i++) pcm[i]=(short)(9000*sin(2*M_PI*120*i/8000.0));
        char d[256]; memset(d,0,sizeof d); int nb=0;
        int rc=mbe_encoderEncodeParms(e,pcm,d,&nb);
        printf("encodeParms rc=%d nb=%d\n", rc, nb);
        mbe_encoderDestroy(e);
    }
    return 0;
}
