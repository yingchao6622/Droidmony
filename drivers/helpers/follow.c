// msh_follow: does in HarmonyOS what a person would do there after Android's connection has changed. A service of init.msh.cfg, because only those have the permissions.
// Wi-Fi: Android has gone to a network HarmonyOS has never seen: it is made known and joined (drivers/wifi says yes to the one Android is on). Each change is acted on once, so what is switched off in HarmonyOS stays off.
// SIM: mobile data belongs to the card that Android uses for it.
// Brightness: the one of Android.
// Volume: watches /dev/msh/volume for Android -> HarmonyOS writes and sends D_VOL over MSHDISP for HarmonyOS -> Android.
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "vol.h"
/// As in HarmonyOS' wifi_device_config.h, with room for what newer versions add.
typedef struct { char ssid[33]; unsigned char bssid[6]; int bssidType; char key[65]; int security,id; unsigned freq; int wapi,ipType; unsigned ip[5]; int hidden; char more[2048]; } Wifi;
static int value(const char*file,const char*k,char*o,int n){ char b[1200]; int f=open(file,O_RDONLY|O_CLOEXEC); if(f<0)return 0; long l=read(f,b,sizeof b-1); close(f); if(l<=0)return 0; b[l]=0; size_t kl=strlen(k); for(char*p=b;p&&*p;p=strchr(p,'\n'),p=p?p+1:p)if(!strncmp(p,k,kl)&&p[kl]=='='){ p+=kl+1; int i=(int)strcspn(p,"\n"); if(i>=n)i=n-1; memcpy(o,p,i); o[i]=0; return 1; } return 0; }
static void*lib(const char*n){ char p[120]; void*l=dlopen(n,RTLD_NOW); if(!l){ snprintf(p,120,"/system/lib64/platformsdk/%s",n); l=dlopen(p,RTLD_NOW); } if(!l)printf("msh_follow: %s\n",dlerror()); return l; }
static int linked(void){ struct ifreq r={0}; strcpy(r.ifr_name,"wlan0"); int s=socket(AF_INET,SOCK_DGRAM|SOCK_CLOEXEC,0),e=ioctl(s,SIOCGIFFLAGS,&r); close(s); return !e&&(r.ifr_flags&IFF_RUNNING); }
static int join(const char*ssid){ static int(*add)(const void*,int*),(*to)(int); if(!add){ void*l=lib("libwifi_sdk.z.so"); if(!l)return -1; add=(int(*)(const void*,int*))dlsym(l,"AddDeviceConfig"); to=(int(*)(int))dlsym(l,"ConnectTo"); if(!add||!to){ add=0; return -1; } }
  static Wifi w; memset(&w,0,sizeof w); strncpy(w.ssid,ssid,32); char t[24]="2"; value("/dev/msh/wifi","security",t,24); int s=atoi(t); w.security=s==0?0:s==4?3:s==6?6:2; if(s!=0&&s!=6)strcpy(w.key,"msh-no-password"); w.ipType=1; w.id=-1; int id=-1,e=add(&w,&id); if(!e)e=to(id); printf("msh_follow: a new Wi-Fi network: %d (as number %d)\n",e,id); fflush(stdout); return e; }
static int data(int slot){ static long me[256]; static int(*set)(void*,int); if(!set){ void*l=lib("libtel_cellular_data_api.z.so"); if(!l)return -1; void(*make)(void*)=(void(*)(void*))dlsym(l,"_ZN4OHOS9Telephony18CellularDataClientC1Ev"); /* no such thing in a version: its fields start as zeros */ set=(int(*)(void*,int))dlsym(l,"_ZN4OHOS9Telephony18CellularDataClient28SetDefaultCellularDataSlotIdEi"); if(!set)return -1; if(make)make(me); } int e=set(me,slot); printf("msh_follow: mobile data on card %d: %d\n",slot+1,e); fflush(stdout); return e; }
typedef struct {
  long me[256];
  _Bool(*set)(void*,unsigned,unsigned,_Bool);
  unsigned(*get)(void*,unsigned);
  unsigned(*get_max)(void*);
  _Bool(*is_auto)(void*);
  _Bool(*set_auto)(void*,_Bool);
  int ready;
} BrightApi;
static int bright_init(BrightApi*a){
  if(a->ready)return a->set?0:-1;
  a->ready=1;
  void*l=lib("libdisplaymgr.z.so"); if(!l)return -1;
  void(*make)(void*)=(void(*)(void*))dlsym(l,"_ZN4OHOS15DisplayPowerMgr21DisplayPowerMgrClientC1Ev");
  a->set=(_Bool(*)(void*,unsigned,unsigned,_Bool))dlsym(l,"_ZN4OHOS15DisplayPowerMgr21DisplayPowerMgrClient13SetBrightnessEjjb");
  a->get=(unsigned(*)(void*,unsigned))dlsym(l,"_ZN4OHOS15DisplayPowerMgr21DisplayPowerMgrClient13GetBrightnessEj");
  a->get_max=(unsigned(*)(void*))dlsym(l,"_ZN4OHOS15DisplayPowerMgr21DisplayPowerMgrClient16GetMaxBrightnessEv");
  a->is_auto=(_Bool(*)(void*))dlsym(l,"_ZN4OHOS15DisplayPowerMgr21DisplayPowerMgrClient22IsAutoAdjustBrightnessEv");
  a->set_auto=(_Bool(*)(void*,_Bool))dlsym(l,"_ZN4OHOS15DisplayPowerMgr21DisplayPowerMgrClient20AutoAdjustBrightnessEb");
  if(!make||!a->set){ printf("msh_follow: no way to set the brightness\n"); a->set=0; return -1; }
  make(a->me);
  return 0;
}
static int light_send(int*sock,uint32_t scaled){
  if(*sock<0){
    int s=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0);
    if(s<0)return -1;
    struct sockaddr_un u; memset(&u,0,sizeof u); u.sun_family=AF_UNIX; strcpy(u.sun_path,VOL_MSHDISP);
    if(connect(s,(struct sockaddr*)&u,offsetof(struct sockaddr_un,sun_path)+strlen(VOL_MSHDISP)+1)){ close(s); return -1; }
    *sock=s;
  }
  uint8_t hdr[VOL_D_HEAD]; memset(hdr,0,sizeof hdr);
  uint32_t type=LIGHT_D_TYPE;
  memcpy(hdr,&type,sizeof type);
  memcpy(hdr+4,&scaled,sizeof scaled);
  ssize_t n; do n=send(*sock,hdr,sizeof hdr,MSG_NOSIGNAL); while(n<0&&errno==EINTR);
  if(n!=(ssize_t)sizeof hdr){ close(*sock); *sock=-1; return -1; }
  return 0;
}
static void*light(void*x){
  (void)x;
  const char*p="/dev/msh/brightness";
  static BrightApi api;
  int in=inotify_init1(IN_CLOEXEC|IN_NONBLOCK),wd=-1,need_read=1;
  int had=0,no=0,sock=-1,logged=0,auto_off=0;
  unsigned last_b=0,max_b=255;
  for(;;){
    if(in>=0&&wd<0){ wd=inotify_add_watch(in,"/dev/msh",IN_CLOSE_WRITE|IN_MOVED_TO); if(wd>=0)need_read=1; }
    int wrote=need_read; need_read=0;
    if(in>=0){
      char evbuf[512] __attribute__((aligned(8)));
      ssize_t n;
      while((n=read(in,evbuf,sizeof evbuf))>0){
        for(ssize_t off=0;off<n;){
          struct inotify_event*ev=(struct inotify_event*)(evbuf+off);
          off+=(ssize_t)(sizeof(*ev)+ev->len);
          if(ev->mask&IN_IGNORED)wd=-1;
          if(ev->mask&IN_Q_OVERFLOW)wrote=1;
          if(ev->len>0&&strcmp(ev->name,"brightness")==0)wrote=1;
        }
      }
    }
    if(wrote||had==0){
      char b[16]; int f=open(p,O_RDONLY|O_CLOEXEC); long l=f<0?-1:read(f,b,sizeof b-1); if(f>=0)close(f);
      int n=l>0?(b[l]=0,atoi(b)):0;
      if(n>0&&n!=had){
        if(bright_init(&api)<0)return 0;
        if(!auto_off&&api.set_auto){
          if(!api.is_auto||api.is_auto(api.me)){
            _Bool ok=api.set_auto(api.me,0);
            printf("msh_follow: disable auto-brightness: %d\n",(int)ok);
            fflush(stdout);
            if(ok)auto_off=1;
          } else {
            auto_off=1;
          }
        }
        if(!api.set(api.me,(unsigned)n,0,0)){
          if(++no%30==1)printf("msh_follow: the brightness is not taken yet\n");
          sleep(1); continue;
        }
        if(api.get_max){ unsigned mx=api.get_max(api.me); if(mx>0&&mx<=65535)max_b=mx; }
        unsigned cur=(api.get)?api.get(api.me,0):(unsigned)n;
        if(cur==0||cur>max_b)cur=(unsigned)n;
        if(!had)printf("msh_follow: brightness %d (max %u)\n",n,max_b);
        had=n; no=0; last_b=cur;
        light_send(&sock,(uint32_t)((uint64_t)cur*LIGHT_FULL/max_b));
      }
    }
    if(had>0&&api.get){
      unsigned cur=api.get(api.me,0);
      if(cur>0&&cur<=max_b&&cur!=last_b){
        last_b=cur;
        uint32_t scaled=(uint32_t)((uint64_t)cur*LIGHT_FULL/max_b);
        light_send(&sock,scaled);
        if(logged<8){ logged++; printf("msh_follow: harmony brightness %u/%u -> %u\n",cur,max_b,scaled); }
      }
    }
    if(in>=0){ struct pollfd pfd={in,POLLIN,0}; poll(&pfd,1,200); }
    else usleep(200000);
  }
}
// ---- Volume sync (AudioSystemManager STREAM_MUSIC = 1 <-> Android via D_VOL & /dev/msh/volume) ----
typedef struct {
  void*(*get_inst)(void);
  int32_t(*get_min)(void*,int32_t);
  int32_t(*get_max)(void*,int32_t);
  int32_t(*get_deg)(void*,int32_t,int32_t);
  int32_t(*set_deg)(void*,int32_t,int32_t,int32_t);
  int32_t(*get_usage)(void*,int32_t);
  int32_t(*set_vol)(void*,int32_t,int32_t,int32_t);
  int32_t(*is_mute_usage)(void*,int32_t,bool*);
  int32_t(*set_mute)(void*,int32_t,bool,const int32_t*);
  void*mgr;
  int use_deg;
} VolApi;
static int64_t vol_now_ms(void){ struct timespec ts; clock_gettime(CLOCK_MONOTONIC,&ts); return (int64_t)ts.tv_sec*1000+ts.tv_nsec/1000000; }
static int vol_init(VolApi*a){
  memset(a,0,sizeof *a);
  void*l=lib("libaudio_client.z.so");
  if(!l)return -1;
  a->get_inst=(void*(*)(void))dlsym(l,"_ZN4OHOS13AudioStandard18AudioSystemManager11GetInstanceEv");
  a->get_min=(int32_t(*)(void*,int32_t))dlsym(l,"_ZN4OHOS13AudioStandard18AudioSystemManager12GetMinVolumeENS0_15AudioStreamTypeE");
  a->get_max=(int32_t(*)(void*,int32_t))dlsym(l,"_ZN4OHOS13AudioStandard18AudioSystemManager12GetMaxVolumeENS0_15AudioStreamTypeE");
  a->get_deg=(int32_t(*)(void*,int32_t,int32_t))dlsym(l,"_ZN4OHOS13AudioStandard18AudioSystemManager15GetVolumeDegreeENS0_15AudioStreamTypeEi");
  a->set_deg=(int32_t(*)(void*,int32_t,int32_t,int32_t))dlsym(l,"_ZN4OHOS13AudioStandard18AudioSystemManager15SetVolumeDegreeENS0_15AudioStreamTypeEii");
  a->get_usage=(int32_t(*)(void*,int32_t))dlsym(l,"_ZN4OHOS13AudioStandard18AudioSystemManager16GetVolumeByUsageENS0_11StreamUsageE");
  a->set_vol=(int32_t(*)(void*,int32_t,int32_t,int32_t))dlsym(l,"_ZN4OHOS13AudioStandard18AudioSystemManager9SetVolumeENS0_15AudioStreamTypeEii");
  a->is_mute_usage=(int32_t(*)(void*,int32_t,bool*))dlsym(l,"_ZN4OHOS13AudioStandard18AudioSystemManager19IsStreamMuteByUsageENS0_11StreamUsageERb");
  a->set_mute=(int32_t(*)(void*,int32_t,bool,const int32_t*))dlsym(l,"_ZN4OHOS13AudioStandard18AudioSystemManager7SetMuteENS0_15AudioStreamTypeEbRKNS0_10DeviceTypeE");
  if(!a->get_inst){ printf("msh_follow: no AudioSystemManager::GetInstance\n"); return -1; }
  if(!(a->get_deg&&a->set_deg)&&!(a->get_usage&&a->set_vol&&a->get_min&&a->get_max)){
    printf("msh_follow: no usable AudioSystemManager volume symbols\n"); return -1;
  }
  a->mgr=a->get_inst();
  if(!a->mgr){ printf("msh_follow: AudioSystemManager::GetInstance returned null\n"); return -1; }
  a->use_deg=(a->get_deg&&a->set_deg)?1:0;
  return 0;
}
static int vol_read(VolApi*a,int32_t*minv,int32_t*maxv,int32_t*val,uint32_t*mute){
  if(!a->mgr)return -1;
  if(a->use_deg){
    int32_t d=a->get_deg(a->mgr,1,0);
    if(d>=0&&d<=100){ *minv=0; *maxv=100; *val=d; }
    else if(a->get_usage&&a->set_vol&&a->get_min&&a->get_max){ a->use_deg=0; }
    else return -1;
  }
  if(!a->use_deg){
    int32_t mn=a->get_min(a->mgr,1),mx=a->get_max(a->mgr,1),v=a->get_usage(a->mgr,1);
    if(mn<0||mx<mn||v<0)return -1;
    *minv=mn; *maxv=mx; *val=v;
  }
  bool m=false;
  if(a->is_mute_usage&&a->is_mute_usage(a->mgr,1,&m)==0) *mute=m?1u:0u;
  else *mute=(*minv==0&&*val==0)?1u:0u;
  return 0;
}
static int vol_apply(VolApi*a,int32_t val,uint32_t mute){
  if(!a->mgr)return -1;
  int32_t r=0;
  if(a->set_mute){
    bool cur=false;
    int32_t dev=0;
    if(!a->is_mute_usage||a->is_mute_usage(a->mgr,1,&cur)!=0||cur!=(mute!=0)){
      int32_t mr=a->set_mute(a->mgr,1,mute!=0,&dev);
      if(mr<0&&r==0)r=mr;
    }
  }
  if(!mute||!a->set_mute){
    int32_t vr=a->use_deg?a->set_deg(a->mgr,1,val,0):a->set_vol(a->mgr,1,val,0);
    if(vr<0)r=vr;
  }
  return r;
}
static int vol_connect(void){
  int s=socket(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0);
  if(s<0)return -1;
  struct sockaddr_un u; memset(&u,0,sizeof u); u.sun_family=AF_UNIX; strcpy(u.sun_path,VOL_MSHDISP);
  if(connect(s,(struct sockaddr*)&u,offsetof(struct sockaddr_un,sun_path)+strlen(VOL_MSHDISP)+1)){ close(s); return -1; }
  uint8_t hdr[VOL_D_HEAD]; memset(hdr,0,sizeof hdr);
  uint32_t type=VOL_D_TYPE; memcpy(hdr,&type,sizeof type);
  ssize_t n; do n=send(s,hdr,sizeof hdr,MSG_NOSIGNAL); while(n<0&&errno==EINTR);
  if(n!=(ssize_t)sizeof hdr){ close(s); return -1; }
  return s;
}
static int vol_send(int*sock,uint32_t kind,uint32_t session,uint32_t seq,int32_t minv,int32_t maxv,int32_t val,uint32_t mute){
  if(*sock<0)return -1;
  struct VolMsg m; memset(&m,0,sizeof m);
  m.kind=kind; m.session=session; m.seq=seq; m.min=minv; m.max=maxv; m.value=val; m.mute=mute;
  ssize_t n; do n=send(*sock,&m,sizeof m,MSG_NOSIGNAL); while(n<0&&errno==EINTR);
  if(n!=(ssize_t)sizeof m){ close(*sock); *sock=-1; return -1; }
  return 0;
}
static int vol_read_cmd(uint32_t*session,uint32_t*seq,int32_t*val,uint32_t*mute){
  char b[96]; int f=open("/dev/msh/volume",O_RDONLY|O_CLOEXEC);
  if(f<0)return -1;
  ssize_t l=read(f,b,sizeof b-1); close(f);
  if(l<=0)return -1;
  b[l]=0;
  unsigned int s=0,q=0,m=0; int v=0;
  if(sscanf(b,"%u %u %d %u",&s,&q,&v,&m)!=4)return -1;
  *session=s; *seq=q; *val=v; *mute=m?1u:0u;
  return 0;
}
static void*volume_loop(void*x){
  (void)x;
  VolApi api;
  if(vol_init(&api)<0)return 0;
  int in=inotify_init1(IN_CLOEXEC|IN_NONBLOCK);
  int wd=-1,need_read=1;
  if(in>=0){ wd=inotify_add_watch(in,"/dev/msh",IN_CLOSE_WRITE|IN_MOVED_TO); if(wd>=0)need_read=1; }
  int sock=-1,ready=0,warned=0;
  int32_t last_min=0,last_max=0,last_val=-1; uint32_t last_mute=0;
  uint32_t last_cmd_session=0,last_cmd_seq=0,pending_seq=0,pending_mute=0; int32_t pending_val=0; int64_t pending_until=0;
  for(;;){
    if(in>=0&&wd<0){ wd=inotify_add_watch(in,"/dev/msh",IN_CLOSE_WRITE|IN_MOVED_TO); if(wd>=0)need_read=1; }
    if(sock<0){
      sock=vol_connect(); ready=0;
      if(sock<0){ sleep(1); continue; }
    }
    int32_t mn=0,mx=0,v=0; uint32_t mu=0;
    if(!ready){
      if(vol_read(&api,&mn,&mx,&v,&mu)==0){
        if(vol_send(&sock,VOL_READY,0,0,mn,mx,v,mu)==0){
          last_min=mn; last_max=mx; last_val=v; last_mute=mu; ready=1;
          printf("msh_follow: volume sync ready (%s %d..%d val=%d mute=%u)\n",api.use_deg?"deg":"idx",mn,mx,v,mu);
          fflush(stdout);
        }
      } else { sleep(1); continue; }
    }
    // Check inotify for Android -> HarmonyOS writes (handles both write+close and atomic renameTo)
    int wrote=need_read;
    need_read=0;
    if(in>=0){
      char evbuf[512] __attribute__((aligned(8)));
      ssize_t n;
      while((n=read(in,evbuf,sizeof evbuf))>0){
        for(ssize_t off=0;off<n;){
          struct inotify_event*ev=(struct inotify_event*)(evbuf+off);
          off+=(ssize_t)(sizeof(*ev)+ev->len);
          if(ev->mask&IN_IGNORED)wd=-1;
          if(ev->mask&IN_Q_OVERFLOW)wrote=1;
          if(ev->len>0&&strcmp(ev->name,"volume")==0)wrote=1;
        }
      }
    }
    if(wrote){
      uint32_t cs=0,cq=0,cm=0; int32_t cv=0;
      if(vol_read_cmd(&cs,&cq,&cv,&cm)==0&&cq!=0&&!(cs==last_cmd_session&&cq==last_cmd_seq)){
        last_cmd_session=cs; last_cmd_seq=cq;
        int ar=vol_apply(&api,cv,cm);
        if(ar<0&&!warned){ warned=1; printf("msh_follow: volume set failed: %d\n",ar); fflush(stdout); }
        pending_seq=cq; pending_val=cv; pending_mute=cm; pending_until=vol_now_ms()+1000;
        int32_t rmn=mn,rmx=mx,rv=cv; uint32_t rmu=cm;
        if(vol_read(&api,&rmn,&rmx,&rv,&rmu)==0){
          last_min=rmn; last_max=rmx; last_val=rv; last_mute=rmu;
          if(rv==cv&&rmu==cm)pending_seq=0;
        }
        vol_send(&sock,ar<0?VOL_ERROR:VOL_ACK,cs,cq,last_min,last_max,last_val,last_mute);
      }
    }
    // Poll current HarmonyOS volume so both playback and idle Control Center slider changes are forwarded
    if(ready&&vol_read(&api,&mn,&mx,&v,&mu)==0){
      if(mn!=last_min||mx!=last_max||v!=last_val||mu!=last_mute){
        uint32_t tag=0;
        if(pending_seq&&vol_now_ms()<=pending_until&&v==pending_val&&mu==pending_mute){
          tag=pending_seq; pending_seq=0;
        } else if(pending_seq&&vol_now_ms()>pending_until){
          pending_seq=0;
        }
        last_min=mn; last_max=mx; last_val=v; last_mute=mu;
        vol_send(&sock,VOL_CHANGED,0,tag,mn,mx,v,mu);
      } else if(pending_seq&&vol_now_ms()>pending_until){
        pending_seq=0;
      }
    }
    if(in>=0){ struct pollfd pfd={in,POLLIN,0}; poll(&pfd,1,200); }
    else usleep(200000);
  }
}
int main(void){ pthread_t t,vt; char seen[40]="",now[40],b[8]; int quiet=0,slot=-1,tries=0,asked=0; freopen("/dev/kmsg","w",stdout); setvbuf(stdout,0,_IOLBF,0); pthread_create(&t,0,light,0); pthread_create(&vt,0,volume_loop,0);
  for(int t=0;;t++,sleep(2)){ if(t>12){ /* at the start HarmonyOS joins by itself what the app has written into its list */ if(!value("/dev/msh/wifi","ssid",now,40))now[0]=0; if(strcmp(now,seen)){ strcpy(seen,now); quiet=tries=0; } else if(now[0]&&tries<3){ if(linked())tries=3; else if(++quiet>=4){ quiet=0; tries=join(now)?tries+1:3; } } }
    int k=value("/dev/msh/sim1","data",b,8)&&*b=='1'; if(k!=slot&&value("/dev/msh/sim","data",b,8)&&(!data(k)||++asked==15)){ slot=k; asked=0; } // the telephony service comes up later than this; a version without a place for cards never answers
  } }
