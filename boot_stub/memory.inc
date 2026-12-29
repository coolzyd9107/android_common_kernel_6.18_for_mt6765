void *memcpy(void *to,const void *from,size_t n){
 uint8_t *d=to;const uint8_t *s=from;for(size_t i=0;i<n;i++)d[i]=s[i];return to;
}
void *memmove(void *to,const void *from,size_t n){
 if((uintptr_t)to<=(uintptr_t)from)return memcpy(to,from,n);
 uint8_t *d=to;const uint8_t *s=from;while(n){n--;d[n]=s[n];}return to;
}
void *memset(void *to,int v,size_t n){
 uint8_t *d=to;for(size_t i=0;i<n;i++)d[i]=v;return to;
}
int memcmp(const void *a,const void *b,size_t n){
 const uint8_t *l=a,*r=b;for(size_t i=0;i<n;i++)if(l[i]!=r[i])return (int)l[i]-r[i];return 0;
}
extern const uint8_t packed_data[],packed_end[];
