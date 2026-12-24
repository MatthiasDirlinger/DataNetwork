#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lzhuf.h"

static unsigned char *slurp(const char *p, size_t *n)
{
    FILE *f=fopen(p,"rb"); if(!f){perror(p);exit(1);}
    fseek(f,0,SEEK_END); long l=ftell(f); fseek(f,0,SEEK_SET);
    unsigned char *b=malloc((size_t)l); *n=fread(b,1,(size_t)l,f); fclose(f); return b;
}
int main(int argc, char **argv)
{
    if (argc==3 && !strcmp(argv[1],"rt")) {
        size_t n; unsigned char *in=slurp(argv[2],&n);
        uint8_t *c=NULL; size_t cn=0;
        if (lzhuf_compress(in,n,1,&c,&cn)!=0){printf("compress fehler\n");return 1;}
        uint8_t *d=NULL; size_t dn=0;
        if (lzhuf_decompress(c,cn,1,&d,&dn)!=0){printf("decompress fehler\n");return 1;}
        printf("in=%zu comp=%zu out=%zu %s\n", n, cn, dn, (dn==n&&!memcmp(in,d,n))?"OK":"MISMATCH");
        return 0;
    }
    if (argc==5 && !strcmp(argv[1],"dec")) {
        size_t n; unsigned char *in=slurp(argv[2],&n);
        size_t rn; unsigned char *ref=slurp(argv[4],&rn);
        int crc=atoi(argv[3]);
        uint8_t *d=NULL; size_t dn=0;
        if (lzhuf_decompress(in,n,crc,&d,&dn)!=0){printf("decompress fehler\n");return 1;}
        printf("entpackt=%zu ref=%zu %s\n", dn, rn, (dn==rn&&!memcmp(d,ref,dn))?"OK":"MISMATCH");
        return 0;
    }
    printf("usage\n"); return 1;
}
