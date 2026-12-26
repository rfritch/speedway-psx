// Offline Sega Model 1/2 sound board: 68000 + 2 x MultiPCM + YM3438 timers. Usage:
//   m1snd snd.bin pcm1.bin pcm2.bin out.raw seconds t:hex,hex.. [t:hex..]
// out.raw = interleaved int16: chip1 L,R, chip2 L,R at 44643 Hz. Key-ons go to stdout.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef int8_t s8; typedef int16_t s16; typedef int32_t s32;
static u8 rom[0x100000], ram[0x10000]; static u8 *pcmrom[2];
#define RATE 44643.0
#define CPS (10000000.0/RATE)
static double now; static long nsamp; static int quiet;
// ---------------------------------------------------------------- MultiPCM
typedef struct { u8 r[8]; int on, state; double pos, vol; u32 base; int lp, end; int ar,d1r,dl,d2r,krs,rr, smp; double aS,d1S,d2S,rS; double tl; } Slot;
typedef struct { Slot s[28]; int cur, adr; u32 bank; } Chip;
static Chip chip[2];
static const double BT[64]={0,0,0,0,6222.95,4978.37,4148.66,3556.01,3111.47,2489.21,2074.33,1778.00,1555.74,1244.63,1037.19,889.02,777.87,622.31,518.59,444.54,388.93,311.16,259.32,222.27,194.47,155.60,129.66,111.16,97.23,77.82,64.85,55.60,48.62,38.91,32.43,27.80,24.31,19.46,16.24,13.92,12.15,9.75,8.12,6.98,6.08,4.90,4.08,3.49,3.04,2.49,2.13,1.90,1.72,1.41,1.18,1.04,0.91,0.73,0.59,0.50,0.45,0.45,0.45,0.45};
static double rstep(int rate,int val,int dec){ int r=4*val+rate; if(val==0) r=0; else if(val==15) r=63; if(r>63) r=63; if(r<0) r=0; if(BT[r]==0) return 0; return 1024.0/(BT[r]*(dec?14.32833:1.0)*RATE/1000.0); }
static double step_of(Slot*s){ int o=((s->r[3]>>4)-1)&15, p=((s->r[3]&15)<<6)|(s->r[2]>>2); double f=(1024.0+p)/1024.0; return (o&8)?f/(double)(1<<(16-o)):f*(1<<o); }
static void loadsmp(int c,Slot*s){ int n=s->r[1]|((s->r[2]&1)<<8); u8*h=pcmrom[c]+n*12; s->smp=n; u32 st=((h[0]<<16)|(h[1]<<8)|h[2])&0x3fffff; s->base=st; s->lp=(h[3]<<8)|h[4]; s->end=0x10000-((h[5]<<8)|h[6]); s->ar=h[8]>>4; s->d1r=h[8]&15; s->dl=h[9]>>4; s->d2r=h[9]&15; s->krs=h[10]>>4; s->rr=h[10]&15; s->r[6]=h[7]; s->r[7]=h[11]; }
static void eg(Slot*s){ int o=((s->r[3]>>4)-1)&15; if(o&8)o-=16; int rt=(s->krs!=15)?(o+s->krs)*2+((s->r[3]>>3)&1):0; s->aS=rstep(rt,s->ar,0); s->d1S=rstep(rt,s->d1r,1); s->d2S=rstep(rt,s->d2r,1); s->rS=rstep(rt,s->rr,1); }
static void mw(int c,int a,int v){ Chip*C=&chip[c]; static const int map[32]={0,1,2,3,4,5,6,-1,7,8,9,10,11,12,13,-1,14,15,16,17,18,19,20,-1,21,22,23,24,25,26,27,-1};
 if(a==1){C->cur=map[v&31];return;} if(a==2){C->adr=v>7?7:v;return;} if(a!=0||C->cur<0)return;
 Slot*s=&C->s[C->cur]; int old=s->r[C->adr]; s->r[C->adr]=v;
 if(C->adr==1){ int save=s->r[1]; loadsmp(c,s); s->r[1]=save; eg(s); if(s->on){} }
 else if(C->adr==2||C->adr==3) eg(s);
 else if(C->adr==4){ if(v&0x80){ loadsmp(c,s); eg(s); s->on=1; s->state=0; s->pos=0; s->vol=s->ar==15?1023:0; if(s->base>=0x100000) s->base=(s->base&0xfffff)|C->bank;
     if(!quiet) printf("%.4f c%d s%02d smp %3d rate %6.0f tl %3d pan %d base %06x len %d loop %d eg %x%x%x%x%x%x\n",now/1e7,c+1,C->cur,s->smp,step_of(s)*RATE,s->r[5]>>1,s->r[0]>>4,s->base,s->end,s->lp,s->ar,s->d1r,s->dl,s->d2r,s->krs,s->rr); }
   else if(s->on){ if(s->rr!=15) s->state=3; else s->on=0; if(!quiet)printf("%.4f c%d s%02d off\n",now/1e7,c+1,C->cur); } }
 else if(C->adr==5&&!(v&1)) {} (void)old; }
static double pw[2048];
static void render(int c,double*L,double*R){ Chip*C=&chip[c]; double l=0,r=0; for(int i=0;i<28;i++){ Slot*s=&C->s[i]; if(!s->on)continue;
  int p=(int)s->pos; double f=s->pos-p; int p1=p+1>=s->end?s->lp:p+1; if(p1>=s->end)p1=p; u8*d=pcmrom[c]; double x=((s8)d[(s->base+p)&0x3fffff])*(1-f)+((s8)d[(s->base+p1)&0x3fffff])*f;
  s->pos+=step_of(s); if(s->end-s->lp>0) while(s->pos>=s->end) s->pos-=(s->end-s->lp); else if(s->pos>=s->end) s->pos=s->end-1;
  switch(s->state){case 0: s->vol+=s->aS; if(s->vol>=1023){s->vol=1023; s->state=s->d1S>=1024?2:1;} break; case 1: s->vol-=s->d1S; if(s->vol<=0)s->vol=0; if(s->vol<=((15-s->dl)<<6)) s->state=2; break; case 2: s->vol-=s->d2S; if(s->vol<0)s->vol=0; break; case 3: s->vol-=s->rS; if(s->vol<=0){s->vol=0;s->on=0;} }
  double t=s->r[5]>>1; s->tl+= (t-s->tl)*((s->r[5]&1)?1.0:0.002);
  double g=pw[(int)s->vol]*pow(10,s->tl*(-24.0/64)/20); int pan=s->r[0]>>4; double gl=1,gr=1; if(pan==8)gl=gr=0; else if(pan&8){int k=16-pan; gr=(k&7)==7?0:pow(10,-3.0*k/20);} else if(pan){ gl=(pan&7)==7?0:pow(10,-3.0*pan/20);}
  l+=x*g*gl; r+=x*g*gr; } *L=l; *R=r; }
// ---------------------------------------------------------------- YM3438 timers
static int ya[2], tA,tB,t27; static int yst; static double tAn,tBn; static u8 ymr[2][256]; static long fmkeys;
static void yw(int a,int v){ if(!(a&1)){ya[a>>1]=v;return;} int p=a>>1,r=ya[p]; ymr[p][r]=v; if(p)return; if(r==0x24)tA=(tA&3)|(v<<2); if(r==0x25)tA=(tA&0x3fc)|(v&3); if(r==0x26)tB=v; if(r==0x28&&(v&0xf0)){fmkeys++; if(!quiet) printf("%.4f FM key %02x\n",now/1e7,v);}
 if(r==0x27){ if(v&0x10)yst&=~1; if(v&0x20)yst&=~2; double u=144.0/8000000.0*1e7; if((v&1)&&!(t27&1)) tAn=now+(1024-tA)*u; if((v&2)&&!(t27&2)) tBn=now+(256-tB)*16*u; t27=v; } }
static void ytick(void){ double u=144.0/8000000.0*1e7; if((t27&1)&&now>=tAn){ if(t27&4)yst|=1; tAn+=(1024-tA)*u; } if((t27&2)&&now>=tBn){ if(t27&8)yst|=2; tBn+=(256-tB)*16*u; } }
// ---------------------------------------------------------------- 68000
static u32 D[8],A[8],PC,ssp_; static int S=0x27; static int fX,fN,fZ,fV,fC; static u8 uq[65536]; static int uh,ut; static int uclk;
static u32 rb(u32 a){ a&=0xffffff; if(a<0xc0000)return rom[a]; if(a>=0xf00000)return ram[a&0xffff]; if(a==0xc20001){ return uq[uh==ut?uh:uh++]; } if(a==0xc20003)return (uh!=ut)?7:5; if((a>>4)==0xc4000||(a>>4)==0xc6000)return 0; if((a>>4)==0xd0000)return yst; return 0; }
static u32 rw(u32 a){ return rb(a)<<8|rb(a+1);} static u32 rl(u32 a){return rw(a)<<16|rw(a+2);}
static void wb(u32 a,u32 v){ a&=0xffffff; v&=255; if(a>=0xf00000){ram[a&0xffff]=v;return;} if((a>>4)==0xc4000&&(a&1)&&(a&15)<8){mw(0,(a&15)>>1,v);return;} if((a>>4)==0xc6000&&(a&1)&&(a&15)<8){mw(1,(a&15)>>1,v);return;}
 if(a==0xc50001){chip[0].bank=0x100000*(v&15); if(!quiet)printf("%.4f bank1 %d\n",now/1e7,v);} if(a==0xc70001){chip[1].bank=0x100000*(v&15); if(!quiet)printf("%.4f bank2 %d\n",now/1e7,v);} if((a>>4)==0xd0000&&(a&1)&&(a&15)<8) yw((a&7)>>1,v); }
static void ww(u32 a,u32 v){wb(a,v>>8);wb(a+1,v);} static void wl(u32 a,u32 v){ww(a,v>>16);ww(a+2,v);}
static u32 rd(u32 a,int z){return z==0?rb(a):z==1?rw(a):rl(a);} static void wr(u32 a,int z,u32 v){if(z==0)wb(a,v);else if(z==1)ww(a,v);else wl(a,v);}
static const u32 M[3]={0xff,0xffff,0xffffffff},SG[3]={0x80,0x8000,0x80000000};
static u32 f16(void){u32 v=rw(PC);PC+=2;return v;} static u32 f32(void){u32 v=rl(PC);PC+=4;return v;}
static u32 sx(u32 v,int z){return z==0?(u32)(s32)(s8)v:z==1?(u32)(s32)(s16)v:v;}
static void die(u32 op){ fprintf(stderr,"unknown op %04x at %06x\n",op,PC-2); exit(1);}
static u32 idx(u32 b){u32 e=f16();u32 r=(e&0x8000)?A[(e>>12)&7]:D[(e>>12)&7]; if(!(e&0x800))r=sx(r,1); return b+r+(s8)e;}
typedef struct {int k; u32 a;} EA; // k 0 D,1 A,2 mem,3 imm
static EA ea(int m,int r,int z){ EA e={2,0}; int n=z==0?((r==7)?2:1):z==1?2:4; switch(m){case 0:e.k=0;e.a=r;break;case 1:e.k=1;e.a=r;break;case 2:e.a=A[r];break;case 3:e.a=A[r];A[r]+=n;break;case 4:A[r]-=n;e.a=A[r];break;case 5:{u32 d=sx(f16(),1);e.a=A[r]+d;}break;case 6:e.a=idx(A[r]);break;
 default: switch(r){case 0:e.a=sx(f16(),1);break;case 1:e.a=f32();break;case 2:{u32 p=PC;e.a=p+sx(f16(),1);}break;case 3:{u32 p=PC;e.a=idx(p);}break;case 4:e.k=3;e.a=z==2?f32():f16()&M[z];break;default:die(0);} } return e; }
static u32 eg_(EA e,int z){return e.k==0?D[e.a]&M[z]:e.k==1?A[e.a]&M[z]:e.k==3?e.a:rd(e.a,z);}
static void ep(EA e,int z,u32 v){ if(e.k==0)D[e.a]=(D[e.a]&~M[z])|(v&M[z]); else if(e.k==1)A[e.a]=sx(v,z); else wr(e.a,z,v);}
static void nz(u32 v,int z){fN=!!(v&SG[z]);fZ=!(v&M[z]);fV=fC=0;}
static u32 add(u32 a,u32 b,int x,int z){u32 r=(a+b+x)&M[z]; a&=M[z];b&=M[z]; fV=!!((~(a^b)&(a^r))&SG[z]); fC=fX=!!(((a&b)|((a|b)&~r))&SG[z]); fN=!!(r&SG[z]); fZ=!r; return r;}
static u32 sub(u32 a,u32 b,int x,int z,int cmp){u32 r=(a-b-x)&M[z]; a&=M[z];b&=M[z]; fV=!!(((a^b)&(a^r))&SG[z]); fC=!!(((b&~a)|((b|~a)&r))&SG[z]); if(!cmp)fX=fC; fN=!!(r&SG[z]); fZ=!r; return r;}
static int cc(int c){switch(c){case 0:return 1;case 1:return 0;case 2:return !fC&&!fZ;case 3:return fC||fZ;case 4:return !fC;case 5:return fC;case 6:return !fZ;case 7:return fZ;case 8:return !fV;case 9:return fV;case 10:return !fN;case 11:return fN;case 12:return fN==fV;case 13:return fN!=fV;case 14:return fN==fV&&!fZ;default:return fZ||fN!=fV;}}
static int getsr(void){return S<<8|fX<<4|fN<<3|fZ<<2|fV<<1|fC;} static void setccr(int v){fX=v>>4&1;fN=v>>3&1;fZ=v>>2&1;fV=v>>1&1;fC=v&1;} static void setsr(int v){S=v>>8;setccr(v);}
static void push(u32 v){A[7]-=4;wl(A[7],v);} static u32 pop(void){u32 v=rl(A[7]);A[7]+=4;return v;}
static void step68(void){
 if(uh!=ut && now>=0 && (S&7)<2){ int sr=getsr(); S=(S&~7)|2; push(PC); A[7]-=2; ww(A[7],sr); PC=rl(0x68); now+=44; }
 u32 op=f16(); int m=op>>3&7,r=op&7,R=op>>9&7,z=op>>6&3; now+=8;
 switch(op>>12){
 case 0: { if(op&0x100||(op>>8)==8){ // bit ops / movep
    int bit; if(op&0x100){ if(m==1)die(op); bit=D[R]; } else bit=f16(); int t=z; if(m==0){bit&=31;u32 v=D[r];fZ=!(v>>bit&1); if(t==1)D[r]=v^(1u<<bit); if(t==2)D[r]=v&~(1u<<bit); if(t==3)D[r]=v|(1u<<bit);} else {bit&=7;EA e=ea(m,r,0);u32 v=eg_(e,0);fZ=!(v>>bit&1); if(t==1)v^=1<<bit; if(t==2)v&=~(1<<bit); if(t==3)v|=1<<bit; if(t)ep(e,0,v);} return; }
   if((op&0x3f)==0x3c){ u32 i=f16(); if(z==0){int c=getsr()&31; c=R==0?c|i:R==1?c&i:c^i; setccr(c);} else {int s=getsr(); s=R==0?(int)(s|i):R==1?(int)(s&i):(int)(s^i); setsr(s);} return; }
   u32 i=z==2?f32():f16()&M[z]; EA e=ea(m,r,z); u32 v=eg_(e,z); switch(R){case 0:v|=i;nz(v,z);break;case 1:v&=i;nz(v,z);break;case 2:v=sub(v,i,0,z,0);break;case 3:v=add(v,i,0,z);break;case 5:v^=i;nz(v,z);break;case 6:sub(v,i,0,z,1);return;default:die(op);} ep(e,z,v); return; }
 case 1:case 2:case 3:{ int zz=(op>>12)==1?0:(op>>12)==3?1:2; EA e=ea(m,r,zz); u32 v=eg_(e,zz); int dm=op>>6&7; EA d=ea(dm,R,zz); ep(d,zz,v); if(dm!=1)nz(v,zz); if(m>1||dm>1)now+=8; return; }
 case 4:{ if((op&0x1c0)==0x1c0){EA e=ea(m,r,2);A[R]=e.a;return;} if((op&0x1c0)==0x180)die(op);
   switch(op>>8&15){ case 0: if(z==3){EA e=ea(m,r,1);ep(e,1,getsr());return;} {EA e=ea(m,r,z);u32 v=sub(0,eg_(e,z),fX,z,0);ep(e,z,v);return;}
   case 2:{EA e=ea(m,r,z);ep(e,z,0);nz(0,z);return;}
   case 4: if(z==3){EA e=ea(m,r,1);setccr(eg_(e,1));return;} {EA e=ea(m,r,z);u32 v=sub(0,eg_(e,z),0,z,0);ep(e,z,v);return;}
   case 6: if(z==3){EA e=ea(m,r,1);setsr(eg_(e,1));return;} {EA e=ea(m,r,z);u32 v=~eg_(e,z);ep(e,z,v);nz(v,z);return;}
   case 8: if(z==1){ if(m==0){D[r]=D[r]<<16|D[r]>>16;nz(D[r],2);return;} EA e=ea(m,r,2);push(e.a);return; } if(z>=2){ if(m==0){ if(z==2){D[r]=(D[r]&0xffff0000)|(sx(D[r],0)&0xffff);nz(D[r],1);} else {D[r]=sx(D[r],1);nz(D[r],2);} return; }
       u32 l=f16(); int zz=z-1; if(m==4){ for(int i=0;i<16;i++) if(l>>i&1){ A[r]-=zz==1?2:4; wr(A[r],zz,i<8?A[7-i]:D[15-i]); } } else { EA e=ea(m,r,zz); u32 a=e.a; for(int i=0;i<16;i++) if(l>>i&1){wr(a,zz,i<8?D[i]:A[i-8]);a+=zz==1?2:4;} } now+=30; return; } die(op);
   case 10: if(z==3)die(op); {EA e=ea(m,r,z);nz(eg_(e,z),z);return;}
   case 12: {u32 l=f16(); int zz=z-1; u32 a; if(m==3)a=A[r]; else {EA e=ea(m,r,zz);a=e.a;} for(int i=0;i<16;i++) if(l>>i&1){u32 v=sx(rd(a,zz),zz); if(i<8)D[i]=v; else A[i-8]=v; a+=zz==1?2:4;} if(m==3)A[r]=a; now+=30; return;}
   case 14: if(z==2){EA e=ea(m,r,2);push(PC);PC=e.a;now+=8;return;} if(z==3){EA e=ea(m,r,2);PC=e.a;return;}
     switch(op){case 0x4e71:return;case 0x4e73:{int s=rw(A[7]);A[7]+=2;PC=pop();setsr(s);return;}case 0x4e75:PC=pop();now+=8;return;} die(op); } die(op);}
 case 5:{ if(z==3){ if(m==1){ if(!cc(op>>8&15)){u32 v=(D[r]-1)&0xffff;D[r]=(D[r]&0xffff0000)|v; u32 p=PC;u32 d=sx(f16(),1); if(v!=0xffff)PC=p+d;} else f16(); return;} EA e=ea(m,r,0);ep(e,0,cc(op>>8&15)?255:0);return;} int q=R?R:8; if(m==1){ if(op&0x100)A[r]-=q;else A[r]+=q;return;} EA e=ea(m,r,z);u32 v=eg_(e,z); v=(op&0x100)?sub(v,q,0,z,0):add(v,q,0,z); ep(e,z,v); return; }
 case 6:{ u32 p=PC; u32 d=(op&255)?sx(op&255,0):sx(f16(),1); int c=op>>8&15; if(c==1){push(PC);PC=p+d;now+=10;return;} if(c==0||cc(c))PC=p+d; return; }
 case 7: D[R]=sx(op&255,0); nz(D[R],2); return;
 case 8: case 12:{ int o=op>>6&7; if(o==3||o==7){ EA e=ea(m,r,1); u32 s=eg_(e,1); now+=60; if((op>>12)==12){ u32 v=o==3?(D[R]&0xffff)*s:(u32)((s32)(s16)D[R]*(s32)(s16)s); D[R]=v; nz(v,2);} else { if(!s)die(op); if(o==3){u32 q=D[R]/s,t=D[R]%s; if(q>0xffff){fV=1;return;} D[R]=t<<16|q; nz(q,1);} else {s32 a=D[R],b=(s16)s,q=a/b,t=a%b; if(q!=(s16)q){fV=1;return;} D[R]=(u32)t<<16|(q&0xffff); nz(q,1);} } return; }
   if((op>>12)==12&&(op&0x130)==0x100&&m<2){ int k=op>>3&31; if(k==8){u32 t=D[R];D[R]=D[r];D[r]=t;} else if(k==9){u32 t=A[R];A[R]=A[r];A[r]=t;} else if(k==17){u32 t=D[R];D[R]=A[r];A[r]=t;} else die(op); return; }
   if((op>>12)==8&&(op&0x130)==0x100&&m<2)die(op);
   EA e=ea(m,r,z);u32 v=eg_(e,z); if((op>>12)==8)v|=D[R]; else v&=D[R]; v&=M[z]; nz(v,z); if(op&0x100)ep(e,z,v); else {EA d={0,R};ep(d,z,v);} return; }
 case 9: case 13:{ int isadd=(op>>12)==13; if(z==3){int zz=(op&0x100)?2:1;EA e=ea(m,r,zz);u32 v=sx(eg_(e,zz),zz); A[R]=isadd?A[R]+v:A[R]-v; return;} if((op&0x100)&&m<2){ if(m==0){int oz=fZ;u32 v=isadd?add(D[R],D[r],fX,z):sub(D[R],D[r],fX,z,0);fZ=fZ&&oz;EA d={0,R};ep(d,z,v);return;} die(op);}
   EA e=ea(m,r,z);u32 v=eg_(e,z); if(op&0x100){v=isadd?add(v,D[R],0,z):sub(v,D[R],0,z,0);ep(e,z,v);} else {v=isadd?add(D[R],v,0,z):sub(D[R],v,0,z,0);EA d={0,R};ep(d,z,v);} return; }
 case 11:{ if(z==3){int zz=(op&0x100)?2:1;EA e=ea(m,r,zz);sub(A[R],sx(eg_(e,zz),zz),0,2,1);return;} if(op&0x100){ if(m==1){u32 b=rd(A[r],z);A[r]+=1<<z;u32 a=rd(A[R],z);A[R]+=1<<z;sub(a,b,0,z,1);return;} EA e=ea(m,r,z);u32 v=eg_(e,z)^D[R];v&=M[z];nz(v,z);ep(e,z,v);return;} EA e=ea(m,r,z);sub(D[R],eg_(e,z),0,z,1);return; }
 case 14:{ int cnt,ty,left=op>>8&1; EA e; int zz=z; if(z==3){ty=R&3;cnt=1;zz=1;e=ea(m,r,1);} else {ty=op>>3&3;cnt=(op&0x20)?D[R]&63:(R?R:8);e.k=0;e.a=r;} u32 v=eg_(e,zz); int c=0; fV=0; int bits=8<<zz; u32 v0=v; (void)v0; if(cnt==0)c=ty==2?fX:0; for(int i=0;i<cnt;i++){ if(left){c=!!(v&SG[zz]); u32 n=(v<<1)&M[zz]; if(ty==3)n|=c; if(ty==2)n|=fX; if(ty==0&&((n^v)&SG[zz]))fV=1; v=n;} else {c=v&1; u32 n=v>>1; if(ty==0)n|=v&SG[zz]; if(ty==3&&c)n|=SG[zz]; if(ty==2&&fX)n|=SG[zz]; v=n;} if(ty!=3)fX=c; } (void)bits; fN=!!(v&SG[zz]);fZ=!v;fC=c; ep(e,zz,v); now+=2*cnt; return; }
 default: die(op); } }
int main(int c,char**v){ FILE*f=fopen(v[1],"rb");fread(rom,1,sizeof rom,f);fclose(f); for(int i=0;i<2;i++){pcmrom[i]=calloc(1,0x400000);f=fopen(v[2+i],"rb");fread(pcmrom[i],1,0x400000,f);fclose(f);}
 for(int i=0;i<1024;i++) pw[i]=pow(10,-(96.0-96.0*i/1023)/20);
 f=strcmp(v[4],"-")?fopen(v[4],"wb"):0; double secs=atof(v[5]); int ev=6; A[7]=rl(0);PC=rl(4);
 if(getenv("QUIET"))quiet=1; long total=secs*RATE; static s16 buf[4*4096]; int bn=0;
 for(nsamp=0;nsamp<total;nsamp++){ double lim=(nsamp+1)*CPS; while(now<lim){ step68(); ytick(); }
  while(ev<c && atof(v[ev])<=now/1e7){ char*p=strchr(v[ev],':')+1; while(*p){uq[ut++]=strtol(p,&p,16); if(*p==',')p++;} ev++; }
  if(f){ double o[4]; render(0,o,o+1); render(1,o+2,o+3); for(int k=0;k<4;k++){double x=o[k]*64; buf[bn*4+k]=x>32767?32767:x<-32768?-32768:(s16)x;} if(++bn==4096){fwrite(buf,8,bn,f);bn=0;} } }
 if(f){fwrite(buf,8,bn,f);fclose(f);} fprintf(stderr,"done pc=%06x fmkeys=%ld\n",PC,fmkeys); return 0; }
