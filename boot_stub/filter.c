// SPDX-License-Identifier: 0BSD
#include <stdio.h>
#include "filter.h"
static uint32_t words[43465216/4];
int main(int argc,char **argv){
 if(argc!=2||fread(words,1,sizeof(words),stdin)!=sizeof(words)||fgetc(stdin)!=EOF)return 2;
 filter(words,sizeof(words)/4,argv[1][0]=='e');
 return fwrite(words,1,sizeof(words),stdout)!=sizeof(words);
}
