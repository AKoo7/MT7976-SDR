/* spectrumd - on-device w1700k-sdr spectrum server for the JIDU AX6000.
 * Replaces the host Python (sdrpage.py): captures ICAP snapshots, does the FFT,
 * and serves the sdrui web page + its WebSocket itself, so no host app is needed.
 * Point a browser at http://<router>:8074/.
 *
 * Needs mt7915e_shot.ko in spectrum mode and tm0/tm1 monitor interfaces (run setup.sh
 * logic on the box, or the kit's setup.sh which already does it). Web files served from
 * the directory given by -w (default /tmp/web). One instance; holds /tmp/icapwave.lock.
 *
 * v1: single-channel views (2.4 GHz and 5 GHz, one channel). The full-band and 5 GHz
 * scan views and passband flatten are not yet stitched here (they fall back to one channel).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <math.h>
#include <time.h>
#include <glob.h>
#include <poll.h>
#include <errno.h>
#include <signal.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include "shapes.h"

/* ---------- config, mirrored from sdrpage.py ---------- */
#define FS 40e6
#define BASE (-128.0)
#define STEP 0.5
#define MAXBINS 4096
#define FULLMAX 8192       /* cap on the stitched full-resolution grid a client is offered */
#define NMAX 8192
static const int S5[]={36,40,44,48,52,56,60,64,100,104,108,112,116,120,124,128,132,136,140,144,149,153,157,161,165};
static int chan_freq(int ch){return ch<14?(2407+5*ch):(5000+5*ch);}   /* MHz */
static int is5(int ch){return ch>13;}
static double now_mono(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return t.tv_sec+t.tv_nsec/1e9;}
static double now_wall(void){struct timespec t;clock_gettime(CLOCK_REALTIME,&t);return t.tv_sec+t.tv_nsec/1e9;}

/* ---------- windows ---------- */
static const char *WNAMES[]={"hann","hamming","blackman-harris-4","rectangular"};
static double wcoef(int wi,int k){
    static const double H[]={.5,.5},M[]={.54,.46},B[]={.35875,.48829,.14128,.01168};
    if(wi==0)return k<2?H[k]:0; if(wi==1)return k<2?M[k]:0; if(wi==2)return k<4?B[k]:0; return k==0?1:0;
}
static void window_fill(int wi,int n,double*w,double*sum){
    double s=0; for(int i=0;i<n;i++){double x=2*M_PI*i/n,v=0; for(int k=0;k<4;k++)v+=(k&1?-1:1)*wcoef(wi,k)*cos(k*x); w[i]=v; s+=v;} *sum=s;
}
static double enbw(int wi,int n){double w[1024],s; window_fill(wi,n,w,&s); double e=0; for(int i=0;i<n;i++)e+=w[i]*w[i]; return n*e/(s*s);}

/* ---------- radix-2 complex FFT, cached twiddles/bitrev per n ---------- */
typedef struct {int n; int wi; double win[NMAX]; double wsum; int *rev; double *tw_c,*tw_s;} Plan;
static Plan PLAN={0};
static void plan_make(int n,int wi){
    if(PLAN.n!=n){
        free(PLAN.rev);free(PLAN.tw_c);free(PLAN.tw_s);
        PLAN.rev=malloc(sizeof(int)*n);PLAN.tw_c=malloc(sizeof(double)*n/2);PLAN.tw_s=malloc(sizeof(double)*n/2);
        int lg=0;while((1<<lg)<n)lg++;
        for(int i=0;i<n;i++){int r=0;for(int b=0;b<lg;b++)r|=((i>>b)&1)<<(lg-1-b);PLAN.rev[i]=r;}
        for(int i=0;i<n/2;i++){double a=-2*M_PI*i/n;PLAN.tw_c[i]=cos(a);PLAN.tw_s[i]=sin(a);}
        PLAN.n=n;PLAN.wi=-1;
    }
    if(PLAN.wi!=wi){window_fill(wi,n,PLAN.win,&PLAN.wsum);PLAN.wi=wi;}
}
static void fft(double*re,double*im,int n){
    for(int i=0;i<n;i++){int j=PLAN.rev[i];if(j>i){double t=re[i];re[i]=re[j];re[j]=t;t=im[i];im[i]=im[j];im[j]=t;}}
    for(int len=2;len<=n;len<<=1){int h=len>>1,step=n/len;
        for(int i=0;i<n;i+=len)for(int k=0,ti=0;k<h;k++,ti+=step){
            double c=PLAN.tw_c[ti],s=PLAN.tw_s[ti],ur=re[i+k],ui=im[i+k],vr=re[i+k+h]*c-im[i+k+h]*s,vi=re[i+k+h]*s+im[i+k+h]*c;
            re[i+k]=ur+vr;im[i+k]=ui+vi;re[i+k+h]=ur-vr;im[i+k+h]=ui-vi;}
    }
}
static inline double s14(uint32_t x){x&=0x3fff;return (double)((int)(x^0x2000)-0x2000);}

/* spawn a detached thread with a generous stack (musl defaults to 128 KB) */
static int spawn(void*(*fn)(void*),void*arg){
    pthread_attr_t a;pthread_attr_init(&a);pthread_attr_setstacksize(&a,1<<20);pthread_attr_setdetachstate(&a,PTHREAD_CREATE_DETACHED);
    pthread_t t;int r=pthread_create(&t,&a,fn,arg);pthread_attr_destroy(&a);return r;
}
/* ---------- shared state ---------- */
typedef struct Client Client;
typedef struct {
    int size,wi,averaging,peak,dc; double rate;
} Fft;
static struct {
    pthread_mutex_t lock;
    Fft fft; int view; int last2,last5; int on; int flatten;
    char err[160]; int run; double started; double live;
    int fd[2]; char phy[2][16];          /* icap_shot fds + phy names */
    Client *clients;
    /* rates: frames, snapshots, samples, bytes over last window */
    double rate_frames,rate_snaps,rate_samps,rate_bytes;
    double mark_t; double mark[4]; double cnt[4];
} G;

struct Client {
    int fd; pthread_mutex_t m; pthread_cond_t cv;
    double vstart,vstop; int vbins; double vfps;
    int have; double pend[FULLMAX]; int pn; double pstart,pbw; int pperiods,ppeak;
    uint32_t seq,ack; double sent_at; int open; Client*next;
};

/* current single-channel code (which channel we show) */
static int view_code(void){return (G.view==0||G.view==1)?G.last2:G.last5;}
static double view_sr(void){ /* nominal sample_rate label per view */
    switch(G.view){case 1:return 84e6;case 3:return 665e6;default:return 40e6;} }
static const int SWEEP2[]={1,5,9,13};   /* 2.4 GHz full-band sweep stops */
/* flatten curves interpolated to the current FFT size, cached; [0]=2.4 (SHAPE), [1]=5 (SHAPE5) */
static double *FLAT[2]={0,0}; static int FLATn=0;
static double interp_shape(const float*A,double x){ double p=x*1024.0+512.0; if(p<0)p=0; if(p>1023)p=1023; int i=(int)p; int j=i<1023?i+1:i; return A[i]+(A[j]-A[i])*(p-i); }
static void flatten_make(int n){ if(FLATn==n)return; free(FLAT[0]);free(FLAT[1]);FLAT[0]=malloc(sizeof(double)*n);FLAT[1]=malloc(sizeof(double)*n);
    for(int i=0;i<n;i++){double x=((double)i-n/2.0)/n;double a=interp_shape(SHAPE,x),b=interp_shape(SHAPE5,x);FLAT[0][i]=a<-20?-20:a;FLAT[1][i]=b<-20?-20:b;}FLATn=n; }
/* start Hz and total width Hz of a view, matching sdrpage.py span() */
static void view_span(int view,int n,double*start,double*width){ double bw=FS/n;
    if(view==1){int i=(int)lround(n/2.0-12e6/bw);*start=2412e6+(i-n/2.0)*bw;*width=lround(84e6/bw)*bw;}
    else if(view==3){*start=5170e6;*width=lround(665e6/bw)*bw;}
    else {int code=view_code();*start=chan_freq(code)*1e6-FS/2;*width=FS;} }

/* ---------- tiny JSON status ---------- */
static const char*WINJSON(void){
    static char b[256];int o=0;b[o++]='[';
    for(int i=0;i<4;i++)o+=sprintf(b+o,"%s{\"name\":\"%s\",\"bandwidth\":%.4f}",i?",":"",WNAMES[i],enbw(i,1024));
    b[o++]=']';b[o]=0;return b;
}
static void status_json(char*out,int cap){
    pthread_mutex_lock(&G.lock);
    int code=view_code(); double start,width; view_span(G.view,G.fft.size,&start,&width); double lo=start+width/2;
    int five=G.view>1; int ok = G.live && (now_mono()-G.live<4.0);
    int stops_n = G.view==1?4:G.view==3?25:1; double cover = G.rate_samps/FS/stops_n;
    int sweeping=(G.view==1||G.view==3); int flat=G.flatten||sweeping;
    const char*state=ok?"running":"waiting";
    char msg[200];
    if(ok)msg[0]=0;
    else if(!G.on)strcpy(msg,"Stopped. Press \\u25b6 to start.");
    else if(G.err[0])snprintf(msg,sizeof msg,"No data: %s",G.err);
    else strcpy(msg,"Connecting to the radio.");
    Fft f=G.fft;
    snprintf(out,cap,
      "{\"t\":\"status\",\"state\":\"%s\",\"message\":\"%s\",\"running\":%s,\"time\":%.0f,"
      "\"devices\":{\"source\":\"on-device\",\"controller\":\"spectrumd\"},"
      "\"receiver\":{\"lo\":%.1f,\"sample_rate\":%.1f,\"flatten\":%s,\"flatten_available\":true,\"flatten_active\":%s,\"channels\":1},"
      "\"controller\":{\"mode\":\"managed\",\"command\":\"spectrumd\",\"alive\":true,\"pid\":%d,\"restarts\":%d,\"busy\":null,\"progress\":null,\"error\":null,\"queued\":0,"
        "\"state\":{\"radio\":{\"loaded\":true,\"band\":%d,\"rf_band\":\"%s\",\"lo_hz\":%.1f,\"sample_rate\":%.0f,\"capture_rate\":%.0f},"
        "\"stream\":{\"running\":%s,\"packing\":null,\"sample_rate\":%.1f,\"center_hz\":%.1f,\"channels\":1},"
        "\"rf\":{\"lo_hz\":%.1f,\"agc\":true,\"lna\":null,\"lpf\":null,\"filter_mhz\":null,\"filter_follows_rate\":true,\"lo_range_hz\":[2400000000,5835000000]}}},"
      "\"fft\":{\"size\":%d,\"window\":\"%s\",\"rate\":%g,\"averaging\":%d,\"peak\":%s,\"dc\":%s},"
      "\"spectrum\":{\"fps\":%.1f,\"pairs_used\":%.0f,\"pairs_dropped\":0,\"coverage\":%.5f,\"share\":1,\"workers\":1,\"queued\":0,\"plan\":\"measured\",\"backlog\":0,\"missing\":0,\"retuned\":0},"
      "\"stream\":{\"datagrams\":0,\"slices\":0,\"packed\":0,\"lost\":0,\"skipped\":0,\"late\":0,\"duplicates\":0,\"bad\":0,\"socket_drops\":0,\"events\":0,\"pieces\":0,"
        "\"run\":%d,\"seconds\":%.0f,\"bytes\":%.0f,\"byte_rate\":%.0f,\"datagram_rate\":%.0f,\"sample_rate\":%.0f,\"ring_slices\":1}}",
      state,msg,ok?"true":"false",now_wall()*1e3,
      lo,width,flat?"true":"false",flat?"true":"false",
      getpid(),G.run>0?G.run-1:0,
      G.view,five?"5g":"2g",lo,view_sr(),view_sr(),
      G.on?"true":"false",width,lo,
      lo,
      f.size,WNAMES[f.wi],f.rate,f.averaging,f.peak?"true":"false",f.dc?"true":"false",
      G.rate_frames,G.rate_samps,cover,
      G.run,now_wall()-G.started,G.cnt[3],G.rate_bytes,G.rate_snaps,G.rate_samps);
    pthread_mutex_unlock(&G.lock);
}
static void hello_json(char*out,int cap){
    snprintf(out,cap,
      "{\"t\":\"hello\",\"version\":1,\"client\":1,\"windows\":%s,"
      "\"fft_defaults\":{\"size\":1024,\"window\":\"hann\",\"rate\":30,\"averaging\":0,\"peak\":true,\"dc\":true},"
      "\"max_bins\":%d,\"controller\":true,"
      "\"bands\":[{\"band\":0,\"name\":\"2.4 GHz, one channel\"},{\"band\":1,\"name\":\"2.4 GHz, full band\"},"
      "{\"band\":2,\"name\":\"5 GHz, one channel\"},{\"band\":3,\"name\":\"5 GHz, full scan\"}],"
      "\"rates\":[{\"label\":\"40\",\"sample_rate\":40000000,\"capture_rate\":40000000,\"bands\":[0,2]},"
      "{\"label\":\"84\",\"sample_rate\":84000000,\"capture_rate\":84000000,\"bands\":[1]},"
      "{\"label\":\"665\",\"sample_rate\":665000000,\"capture_rate\":665000000,\"bands\":[3]}],"
      "\"filters\":[],\"max_lna\":0,\"max_lpf\":0}",WINJSON(),MAXBINS);
}

/* ---------- SHA1 + base64 for the WebSocket handshake ---------- */
static void sha1(const unsigned char*d,size_t n,unsigned char o[20]){
    uint32_t h0=0x67452301,h1=0xEFCDAB89,h2=0x98BADCFE,h3=0x10325476,h4=0xC3D2E1F0;
    size_t ml=n*8; size_t tl=n+1; while(tl%64!=56)tl++; unsigned char*m=calloc(tl+8,1); memcpy(m,d,n); m[n]=0x80;
    for(int i=0;i<8;i++)m[tl+7-i]=(ml>>(8*i))&0xff;
    for(size_t c=0;c<tl+8;c+=64){uint32_t w[80];
        for(int i=0;i<16;i++)w[i]=(m[c+4*i]<<24)|(m[c+4*i+1]<<16)|(m[c+4*i+2]<<8)|m[c+4*i+3];
        for(int i=16;i<80;i++){uint32_t v=w[i-3]^w[i-8]^w[i-14]^w[i-16];w[i]=(v<<1)|(v>>31);}
        uint32_t a=h0,b=h1,cc=h2,dd=h3,e=h4;
        for(int i=0;i<80;i++){uint32_t f,k;
            if(i<20){f=(b&cc)|(~b&dd);k=0x5A827999;}else if(i<40){f=b^cc^dd;k=0x6ED9EBA1;}
            else if(i<60){f=(b&cc)|(b&dd)|(cc&dd);k=0x8F1BBCDC;}else{f=b^cc^dd;k=0xCA62C1D6;}
            uint32_t t=((a<<5)|(a>>27))+f+e+k+w[i];e=dd;dd=cc;cc=(b<<30)|(b>>2);b=a;a=t;}
        h0+=a;h1+=b;h2+=cc;h3+=dd;h4+=e;}
    free(m);uint32_t H[5]={h0,h1,h2,h3,h4};for(int i=0;i<5;i++){o[4*i]=H[i]>>24;o[4*i+1]=H[i]>>16;o[4*i+2]=H[i]>>8;o[4*i+3]=H[i];}
}
static void b64(const unsigned char*d,int n,char*o){
    static const char*T="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";int i=0,j=0;
    for(;i+2<n;i+=3){o[j++]=T[d[i]>>2];o[j++]=T[((d[i]&3)<<4)|(d[i+1]>>4)];o[j++]=T[((d[i+1]&15)<<2)|(d[i+2]>>6)];o[j++]=T[d[i+2]&63];}
    if(i<n){o[j++]=T[d[i]>>2];if(i+1<n){o[j++]=T[((d[i]&3)<<4)|(d[i+1]>>4)];o[j++]=T[(d[i+1]&15)<<2];}else{o[j++]=T[(d[i]&3)<<4];o[j++]='=';}o[j++]='=';}
    o[j]=0;
}

/* ---------- WebSocket framing ---------- */
static int send_all(int fd,const void*p,size_t n){const char*b=p;while(n){ssize_t k=write(fd,b,n);if(k<=0)return -1;b+=k;n-=k;}return 0;}
static int ws_send(Client*c,int op,const void*data,size_t n){
    unsigned char h[10];int hl;h[0]=0x80|op;
    if(n<126){h[1]=n;hl=2;}
    else if(n<65536){h[1]=126;h[2]=n>>8;h[3]=n;hl=4;}
    else{h[1]=127;for(int i=0;i<8;i++)h[2+i]=(uint64_t)n>>(56-8*i);hl=10;}
    pthread_mutex_lock(&c->m);int r=send_all(c->fd,h,hl);if(!r)r=send_all(c->fd,data,n);pthread_mutex_unlock(&c->m);return r;
}
static int ws_text(Client*c,const char*s){return ws_send(c,1,s,strlen(s));}
/* read one message (handles masking + continuation); returns opcode, fills *out (<=65536) */
static int ws_recv(int fd,unsigned char*out,int*outn){
    int total=0;
    for(;;){
        unsigned char h[2];int r=0;while(r<2){ssize_t k=read(fd,h+r,2-r);if(k<=0)return -1;r+=k;}
        int op=h[0]&15,mask=h[1]&0x80;uint64_t n=h[1]&127;unsigned char ext[8];
        if(n==126){for(r=0;r<2;){ssize_t k=read(fd,ext+r,2-r);if(k<=0)return -1;r+=k;}n=(ext[0]<<8)|ext[1];}
        else if(n==127){for(r=0;r<8;){ssize_t k=read(fd,ext+r,8-r);if(k<=0)return -1;r+=k;}n=0;for(int i=0;i<8;i++)n=(n<<8)|ext[i];}
        if(!mask||total+n>65536)return -1;
        unsigned char mk[4];for(r=0;r<4;){ssize_t k=read(fd,mk+r,4-r);if(k<=0)return -1;r+=k;}
        for(uint64_t got=0;got<n;){ssize_t k=read(fd,out+total+got,n-got);if(k<=0)return -1;got+=k;}
        for(uint64_t i=0;i<n;i++)out[total+i]^=mk[i&3];
        total+=n;
        if(op>=8){*outn=total;return op;}            /* control frame */
        if(h[0]&0x80){*outn=total;return op?op:1;}    /* FIN */
    }
}

/* ---------- frame delivery to one client ---------- */
static void client_offer(Client*c,const double*v,int n,double start,double bw,int periods,int peak){
    pthread_mutex_lock(&c->m);
    if(c->have && c->pn==n && c->pstart==start && c->pbw==bw && c->ppeak==peak){
        for(int i=0;i<n;i++){double a=c->pend[i],b=v[i];c->pend[i]=isnan(a)?b:isnan(b)?a:(b>a?b:a);}   /* merge, NaN = no data */
        c->pperiods+=periods;
    }else{
        memcpy(c->pend,v,sizeof(double)*n);c->pn=n;c->pstart=start;c->pbw=bw;c->pperiods=periods;c->ppeak=peak;c->have=1;
    }
    pthread_cond_signal(&c->cv);pthread_mutex_unlock(&c->m);
}
/* periodic status push to one client */
static void*status_ticker(void*a){Client*cc=a;char s[4096];while(cc->open){usleep(500000);status_json(s,sizeof s);if(ws_text(cc,s)<0)break;}return NULL;}
/* per-client sender: paces to vfps / ack window, slices + bins, sends binary frame */
static void*client_pump(void*arg){
    Client*c=arg;
    while(c->open){
        pthread_mutex_lock(&c->m);
        struct timespec ts;clock_gettime(CLOCK_REALTIME,&ts);ts.tv_nsec+=500000000;if(ts.tv_nsec>=1000000000){ts.tv_sec++;ts.tv_nsec-=1000000000;}
        pthread_cond_timedwait(&c->cv,&c->m,&ts);
        double fps=c->vfps,wait=c->sent_at+(fps?1/fps:0)-now_mono();
        if(!c->have || c->seq-c->ack>=12 || wait>0){pthread_mutex_unlock(&c->m);if(wait>0 && wait<0.5)usleep((int)(wait*1e6));continue;}
        int n=c->pn;double start=c->pstart,bw=c->pbw;int periods=c->pperiods,peak=c->ppeak;
        static double v[FULLMAX];memcpy(v,c->pend,sizeof(double)*n);c->have=0;c->sent_at=now_mono();
        pthread_mutex_unlock(&c->m);
        /* view window slice */
        int a=0,b=n;
        if(c->vstop>c->vstart){a=(int)((c->vstart-start)/bw);if(a<0)a=0;if(a>n-1)a=n-1;b=(int)ceil((c->vstop-start)/bw);if(b<a+1)b=a+1;if(b>n)b=n;}
        int m=b-a,want=c->vbins;if(want<16)want=16;if(want>MAXBINS)want=MAXBINS;
        double outv[MAXBINS];int bins;
        if(m>want){bins=want;      /* bin down, skipping NaN (no-data) bins; NaN out if a whole bin is empty */
            for(int i=0;i<want;i++){int lo=a+(long)i*m/want,hi=a+(long)(i+1)*m/want;if(hi<=lo)hi=lo+1;
                double acc=peak?-1e30:0;int cc=0;for(int j=lo;j<hi&&j<b;j++){if(isnan(v[j]))continue;if(peak){if(v[j]>acc)acc=v[j];}else acc+=pow(10,v[j]/10);cc++;}
                outv[i]=cc?(peak?acc:10*log10(fmax(acc/cc,1e-16))):NAN;}
        }else{bins=m;for(int i=0;i<m;i++)outv[i]=v[a+i];}
        /* code to bytes; NaN -> 0 = not scanned */
        unsigned char code[MAXBINS];
        for(int i=0;i<bins;i++){if(isnan(outv[i])){code[i]=0;continue;}double q=round((outv[i]-BASE)/STEP);if(q<1)q=1;if(q>255)q=255;code[i]=(unsigned char)q;}
        c->seq++;
        unsigned char buf[48+MAXBINS];
        buf[0]=1;buf[1]=peak?1:0;*(uint16_t*)(buf+2)=bins;*(uint32_t*)(buf+4)=c->seq;
        double h_start=start+a*bw,h_stop=start+b*bw,st=now_wall()*1e3;float fb=BASE,fs=STEP;uint32_t per=periods,blk=1;
        memcpy(buf+8,&h_start,8);memcpy(buf+16,&h_stop,8);memcpy(buf+24,&fb,4);memcpy(buf+28,&fs,4);
        memcpy(buf+32,&per,4);memcpy(buf+36,&blk,4);memcpy(buf+40,&st,8);
        memcpy(buf+48,code,bins);
        if(ws_send(c,2,buf,48+bins)<0)break;
    }
    return NULL;
}

/* ---------- capture + FFT thread ---------- */
static void retune_hw(int ch){char cmd[128];int k=is5(ch);snprintf(cmd,sizeof cmd,"iw dev tm%d set freq %d >/dev/null 2>&1",k,chan_freq(ch));system(cmd);}
/* capture one snapshot of the current channel and add its power spectrum (fftshifted) into acc[] */
static int grab(int ch,int n,Fft*f,double*re,double*im,uint32_t*b,double*acc,int*accn){
    int k=is5(ch),fd=G.fd[k];
    if(fd<0||read(fd,b,8*n)!=8*n)return 0;             /* each read() = a fresh ICAP capture */
    for(int i=0;i<n;i++){uint32_t w=k?b[i]:b[(i&1?n:0)+(i&~1)];re[i]=s14(w>>16);im[i]=s14(w);}
    double mr=0,mi=0;if(f->dc){for(int i=0;i<n;i++){mr+=re[i];mi+=im[i];}mr/=n;mi/=n;}
    for(int i=0;i<n;i++){double wn=PLAN.win[i];re[i]=(re[i]-mr)*wn;im[i]=(im[i]-mi)*wn;}
    fft(re,im,n);double norm=PLAN.wsum*8192.0;norm*=norm;
    if(*accn==0)for(int i=0;i<n;i++)acc[i]=f->peak?-1e30:0;
    for(int i=0;i<n;i++){int j=(i+n/2)%n;double p=(re[j]*re[j]+im[j]*im[j])/norm+1e-16;if(f->peak){if(p>acc[i])acc[i]=p;}else acc[i]+=p;}
    (*accn)++;return 1;
}
static void dB(double*acc,int n,int peak,int cnt,double*out){for(int i=0;i<n;i++)out[i]=10*log10(peak?acc[i]:acc[i]/cnt);}
static void push(double*v,int bins,double start,double bw,int periods,int peak){
    pthread_mutex_lock(&G.lock);G.cnt[0]+=1;for(Client*cl=G.clients;cl;cl=cl->next)client_offer(cl,v,bins,start,bw,periods,peak);pthread_mutex_unlock(&G.lock);
}
static void tick_rates(double tnow,int view){
    pthread_mutex_lock(&G.lock);double t=G.mark_t,win=(view>1?3:1);
    if(tnow-t>=win){G.rate_frames=(G.cnt[0]-G.mark[0])/(tnow-t);G.rate_snaps=(G.cnt[1]-G.mark[1])/(tnow-t);G.rate_samps=(G.cnt[2]-G.mark[2])/(tnow-t);G.rate_bytes=(G.cnt[3]-G.mark[3])/(tnow-t);G.mark_t=tnow;memcpy(G.mark,G.cnt,sizeof G.mark);}
    pthread_mutex_unlock(&G.lock);
}
static void*capture_thread(void*arg){
    (void)arg;
    static double re[NMAX],im[NMAX],outv[FULLMAX];
    static double acc[32][NMAX],tile[32][NMAX];static int accn[32];static uint32_t b[2*NMAX];
    int cur_ch=-1,cur_n=0,cur_wi=-1,cur_view=-1;double t0=0;int k0=0,si=0;
    for(;;){
        pthread_mutex_lock(&G.lock);int on=G.on,view=G.view,flat=G.flatten;Fft f=G.fft;int single=view_code();pthread_mutex_unlock(&G.lock);
        if(!on){usleep(100000);cur_ch=-1;cur_view=-1;continue;}
        int n=f.size;
        if(n!=cur_n||f.wi!=cur_wi){plan_make(n,f.wi);flatten_make(n);cur_n=n;cur_wi=f.wi;cur_view=-1;}
        int sweep=(view==1||view==3);const int*stops=view==1?SWEEP2:S5;int nstops=view==1?4:25,shots=view==1?20:12,band=view>1;
        if(view!=cur_view){cur_view=view;cur_ch=-1;t0=now_mono();k0=0;si=0;for(int i=0;i<32;i++)accn[i]=0;}
        int ch=sweep?stops[si]:single;
        if(ch!=cur_ch){retune_hw(ch);cur_ch=ch;if(!sweep)accn[0]=0;}
        int idx=sweep?si:0;
        if(!grab(ch,n,&f,re,im,b,acc[idx],&accn[idx])){
            pthread_mutex_lock(&G.lock);snprintf(G.err,sizeof G.err,"captures are not completing");pthread_mutex_unlock(&G.lock);usleep(50000);continue;}
        double tnow=now_mono();
        pthread_mutex_lock(&G.lock);G.live=tnow;G.err[0]=0;G.cnt[1]+=1;G.cnt[2]+=n;G.cnt[3]+=16+4*n;pthread_mutex_unlock(&G.lock);
        if(!sweep){
            int kk=(int)((tnow-t0)*f.rate);
            if(kk>k0){int take=accn[0];if(f.averaging&&f.averaging<take)take=f.averaging;    /* note: no per-snapshot history yet; averaging bounds the window loosely */
                dB(acc[0],n,f.peak,accn[0],outv);
                if(flat)for(int i=0;i<n;i++)outv[i]-=FLAT[band][i];
                push(outv,n,chan_freq(ch)*1e6-FS/2,FS/n,kk-k0,f.peak);
                k0=kk;accn[0]=0;(void)take;}
        }else if(accn[si]>=shots){
            dB(acc[si],n,f.peak,accn[si],tile[si]);accn[si]=0;si++;
            if(si>=nstops){si=0;
                double start,width;view_span(view,n,&start,&width);
                int nat=(int)lround(width/(FS/n)),ob=nat>FULLMAX?FULLMAX:nat;double bwo=width/ob;
                for(int j=0;j<ob;j++){double fr=start+(j+0.5)*bwo,val=NAN;
                    for(int s=0;s<nstops;s++){double fc=chan_freq(stops[s])*1e6,lo=fc-10e6,hi=fc+10e6;
                        if(!band){if(s==0)lo=start;if(s==nstops-1)hi=start+width;}
                        if(fr>=lo&&fr<hi){int ti=(int)lround((fr-(fc-FS/2))/(FS/n));if(ti>=0&&ti<n)val=tile[s][ti]-FLAT[band][ti];break;}}
                    outv[j]=val;}
                int kk=(int)((tnow-t0)*f.rate),per=kk-k0;if(per<1)per=1;k0=kk;
                push(outv,ob,start,bwo,per,f.peak);}
        }
        tick_rates(tnow,view);
    }
    return NULL;
}

/* ---------- request handling ---------- */
static void tune_to(double hz,char*notice,int ncap){
    int best=1;double bd=1e18;
    for(int ch=1;ch<=13;ch++){double d=fabs(chan_freq(ch)*1e6-hz);if(d<bd){bd=d;best=ch;}}
    for(int i=0;i<25;i++){int ch=S5[i];double d=fabs(chan_freq(ch)*1e6-hz);if(d<bd){bd=d;best=ch;}}
    pthread_mutex_lock(&G.lock);
    if(is5(best)){G.view=2;G.last5=best;}else{G.view=0;G.last2=best;}
    pthread_mutex_unlock(&G.lock);
    snprintf(notice,ncap,"Channel %d, %d MHz",best,chan_freq(best));
}
static void handle_msg(Client*c,const char*data,int n){
    /* minimal JSON: find "t":"..." and the few numeric/boolean fields we use */
    char t[32]="";const char*p=strstr(data,"\"t\"");if(p){p=strchr(p,':');if(p){p++;while(*p==' '||*p=='"')p++;int i=0;while(*p&&*p!='"'&&i<31)t[i++]=*p++;t[i]=0;}}
    #define NUM(key,dst) do{const char*q=strstr(data,"\"" key "\"");if(q){q=strchr(q,':');if(q)dst=atof(q+1);}}while(0)
    #define BOOLSET(key,dst) do{const char*q=strstr(data,"\"" key "\"");if(q){q=strchr(q,':');if(q){while(*++q==' ');dst=(*q=='t');}}}while(0)
    if(!strcmp(t,"ack")){double s=c->seq;NUM("seq",s);uint32_t a=(uint32_t)s;if(a>c->ack&&a<=c->seq)c->ack=a;}
    else if(!strcmp(t,"ping")){double cc=0;NUM("c",cc);char o[96];snprintf(o,sizeof o,"{\"t\":\"pong\",\"c\":%g,\"s\":%.0f}",cc,now_wall()*1e3);ws_text(c,o);}
    else if(!strcmp(t,"view")){double a=0,b=0,bins=1024,fps=0;NUM("start",a);NUM("stop",b);NUM("bins",bins);NUM("fps",fps);
        pthread_mutex_lock(&c->m);c->vstart=a;c->vstop=b;c->vbins=(int)bins;c->vfps=fps<0?0:fps;pthread_mutex_unlock(&c->m);}
    else if(!strcmp(t,"fft")){pthread_mutex_lock(&G.lock);double v;
        v=G.fft.size;NUM("size",v);if(v==1024||v==2048||v==4096||v==8192)G.fft.size=(int)v;
        const char*q=strstr(data,"\"window\"");if(q){q=strchr(q,':');if(q){q++;while(*q==' '||*q=='"')q++;for(int i=0;i<4;i++)if(!strncmp(q,WNAMES[i],strlen(WNAMES[i])))G.fft.wi=i;}}
        v=G.fft.rate;NUM("rate",v);if(v>=1&&v<=100)G.fft.rate=v;
        v=G.fft.averaging;NUM("averaging",v);{int a=(int)v;for(int x=0;x<=256;x=x?x*2:1)if(a==x)G.fft.averaging=a;if(a==0)G.fft.averaging=0;}
        BOOLSET("peak",G.fft.peak);BOOLSET("dc",G.fft.dc);
        pthread_mutex_unlock(&G.lock);}
    else if(!strcmp(t,"run")){int on=G.on;BOOLSET("on",on);pthread_mutex_lock(&G.lock);G.on=on;if(on){G.err[0]=0;}pthread_mutex_unlock(&G.lock);}
    else if(!strcmp(t,"set")){
        const char*q=strstr(data,"\"flatten\"");if(q){q=strchr(q,':');if(q){while(*++q==' ');pthread_mutex_lock(&G.lock);G.flatten=(*q=='t');pthread_mutex_unlock(&G.lock);}}
        q=strstr(data,"\"band\"");if(q){q=strchr(q,':');if(q){int b=atoi(q+1);if(b>=0&&b<=3){pthread_mutex_lock(&G.lock);G.view=b;pthread_mutex_unlock(&G.lock);}}}
        double lo=0;NUM("lo",lo);if(lo>0){char nt[80],o[160];tune_to(lo,nt,sizeof nt);snprintf(o,sizeof o,"{\"t\":\"notice\",\"level\":\"info\",\"text\":\"%s\"}",nt);ws_text(c,o);}
    }
    if(!strcmp(t,"fft")||!strcmp(t,"run")||!strcmp(t,"set")){char s[4096];status_json(s,sizeof s);ws_text(c,s);}
}

/* serve a static file */
static const char*mime(const char*p){const char*d=strrchr(p,'.');if(!d)return "application/octet-stream";
    if(!strcmp(d,".html"))return "text/html; charset=utf-8";if(!strcmp(d,".js"))return "text/javascript";
    if(!strcmp(d,".css"))return "text/css";if(!strcmp(d,".svg"))return "image/svg+xml";return "application/octet-stream";}
static char WEBDIR[256]="/tmp/web";
static void serve_file(int fd,const char*path){
    char fn[320];const char*rel=!strcmp(path,"/")?"/index.html":path;
    if(strstr(rel,".."))rel="/index.html";
    snprintf(fn,sizeof fn,"%s%s",WEBDIR,rel);
    int ffd=open(fn,O_RDONLY);
    if(ffd<0){const char*h="HTTP/1.1 404 Not Found\r\nContent-Length:9\r\nConnection:close\r\n\r\nnot found";send_all(fd,h,strlen(h));return;}
    off_t sz=lseek(ffd,0,SEEK_END);lseek(ffd,0,SEEK_SET);
    char hd[256];int hl=snprintf(hd,sizeof hd,"HTTP/1.1 200 OK\r\nContent-Type:%s\r\nContent-Length:%lld\r\nCache-Control:no-store\r\nConnection:close\r\n\r\n",mime(fn),(long long)sz);
    send_all(fd,hd,hl);char buf[8192];ssize_t r;while((r=read(ffd,buf,sizeof buf))>0)if(send_all(fd,buf,r))break;close(ffd);
}

static void*conn_thread(void*arg){
    int fd=(int)(long)arg;
    char req[8192];int rl=0;
    while(rl<(int)sizeof req-1){ssize_t k=read(fd,req+rl,sizeof req-1-rl);if(k<=0){close(fd);return NULL;}rl+=k;req[rl]=0;if(strstr(req,"\r\n\r\n"))break;}
    char method[8]="",path[256]="";sscanf(req,"%7s %255s",method,path);
    if(strcmp(path,"/ws")){serve_file(fd,path);close(fd);return NULL;}
    /* WebSocket upgrade */
    char*kp=strcasestr(req,"Sec-WebSocket-Key:");if(!kp){const char*h="HTTP/1.1 400 Bad Request\r\nContent-Length:0\r\nConnection:close\r\n\r\n";send_all(fd,h,strlen(h));close(fd);return NULL;}
    kp+=18;while(*kp==' ')kp++;char key[128];int i=0;while(*kp&&*kp!='\r'&&i<100)key[i++]=*kp++;key[i]=0;
    char cat[160];snprintf(cat,sizeof cat,"%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11",key);unsigned char dg[20];sha1((unsigned char*)cat,strlen(cat),dg);char acc[40];b64(dg,20,acc);
    char resp[256];int hl=snprintf(resp,sizeof resp,"HTTP/1.1 101 Switching Protocols\r\nUpgrade:websocket\r\nConnection:Upgrade\r\nSec-WebSocket-Accept:%s\r\n\r\n",acc);
    send_all(fd,resp,hl);int one=1;setsockopt(fd,IPPROTO_TCP,TCP_NODELAY,&one,sizeof one);
    Client*c=calloc(1,sizeof*c);c->fd=fd;c->vbins=1024;c->open=1;pthread_mutex_init(&c->m,0);pthread_cond_init(&c->cv,0);
    char buf[4096];hello_json(buf,sizeof buf);ws_text(c,buf);status_json(buf,sizeof buf);ws_text(c,buf);
    pthread_mutex_lock(&G.lock);c->next=G.clients;G.clients=c;pthread_mutex_unlock(&G.lock);
    spawn(client_pump,c);
    /* periodic status from this thread via a helper: spawn small ticker */
    /* read loop */
    unsigned char msg[65537];int mn;
    /* status ticker thread */
    spawn(status_ticker,c);
    for(;;){int op=ws_recv(fd,msg,&mn);if(op<0||op==8)break;if(op==9)ws_send(c,10,msg,mn);else if(op==1){msg[mn]=0;handle_msg(c,(char*)msg,mn);}}
    c->open=1;c->open=0;pthread_cond_signal(&c->cv);
    pthread_mutex_lock(&G.lock);Client**pp=&G.clients;while(*pp&&*pp!=c)pp=&(*pp)->next;if(*pp)*pp=c->next;pthread_mutex_unlock(&G.lock);
    usleep(600000);close(fd);
    return NULL;
}

int main(int argc,char**argv){
    int port=8074;
    for(int i=1;i<argc;i++){if(!strcmp(argv[i],"-p")&&i+1<argc)port=atoi(argv[++i]);else if(!strcmp(argv[i],"-w")&&i+1<argc)snprintf(WEBDIR,sizeof WEBDIR,"%s",argv[++i]);}
    signal(SIGPIPE,SIG_IGN);
    pthread_mutex_init(&G.lock,0);
    G.fft.size=1024;G.fft.wi=0;G.fft.rate=30;G.fft.averaging=0;G.fft.peak=1;G.fft.dc=1;
    G.view=0;G.last2=1;G.last5=36;G.on=1;G.started=now_wall();G.mark_t=now_mono();
    /* lock + open the two icap_shot debugfs files */
    int l=open("/tmp/icapwave.lock",O_CREAT|O_RDWR|O_CLOEXEC,0600);
    if(l<0||flock(l,LOCK_EX|LOCK_NB)){fprintf(stderr,"the radio is in use by another page or recording\n");return 7;}
    glob_t g;if(glob("/sys/kernel/debug/ieee80211/phy*/mt76/icap_shot",0,0,&g)||g.gl_pathc<2){fprintf(stderr,"capture driver not loaded: run setup.sh\n");return 4;}
    for(int k=0;k<2;k++){char cmd[160];sscanf(strstr(g.gl_pathv[k],"phy"),"%15[^/]",G.phy[k]);G.fd[k]=open(g.gl_pathv[k],O_RDONLY);
        snprintf(cmd,sizeof cmd,"mt76-test %s set state=idle >/dev/null 2>&1",G.phy[k]);system(cmd);
        if(G.fd[k]<0){fprintf(stderr,"cannot open %s\n",g.gl_pathv[k]);return 5;}}
    spawn(capture_thread,0);
    int s=socket(AF_INET,SOCK_STREAM,0);int one=1;setsockopt(s,SOL_SOCKET,SO_REUSEADDR,&one,sizeof one);
    struct sockaddr_in a={0};a.sin_family=AF_INET;a.sin_addr.s_addr=INADDR_ANY;a.sin_port=htons(port);
    if(bind(s,(void*)&a,sizeof a)||listen(s,16)){perror("bind");return 1;}
    fprintf(stderr,"spectrumd on :%d, web %s\n",port,WEBDIR);
    for(;;){int fd=accept(s,0,0);if(fd<0)continue;spawn(conn_thread,(void*)(long)fd);}
}
