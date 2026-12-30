// What all processes of one HarmonyOS share: one file mapped at the same address everywhere, so pointers in it are valid in every process.
#pragma once
#include "rt.h"
#define ARENA 0x2100000000ul
struct Lock{ u32 w; };                                   // holds the tid of the owner; bit 31: somebody waits
void lock(Lock&l); void unlock(Lock&l);
i64 fwait(u32*w,u32 v,i64 ns=-1); void fwake(u32*w,int n=1);
struct Ids{ u32 r,e,s,gr,ge,gs; i32 ngr; u32 grp[64]; u64 cap; u64 token,ftoken; char ctx[96]; };
extern Ids ids;
struct Work{ Work*n,*p; u32 type; };
struct Q{ Work h; bool empty(){ return h.n==&h; } void init(){ h.n=h.p=&h; } };
static inline void qadd(Q&q,Work*w){ w->p=q.h.p; w->n=&q.h; q.h.p->n=w; q.h.p=w; }
static inline void qdel(Work*w){ if(!w->n)return; w->n->p=w->p; w->p->n=w->n; w->n=w->p=0; }
struct Proc; struct Thread; struct Txn; struct Node;
struct Buf{ Buf*n,*p; u64 off,size,dsz,osz; bool freed,async; Txn*t; Node*node; Buf*next_free; };   // neighbours in address order
struct Death{ Work w; u64 cookie; Death*next; bool sent,late,orphan; };   // sent: told, and "understood" has not come yet; late: given up meanwhile, to be confirmed after that; orphan: its reference is gone
struct Ref{ Work w0; Proc*p; Node*node; u32 h; int strong,weak; Death*death; Ref*nh,*nn,*pn; };         // chains: by handle, by node (hash), all refs of the node
struct Node{ Work w; Proc*p; u64 ptr,cookie; int strong,weak,lstrong; bool told,pend,toldw,pendw,async_busy,fds,secctx,queued; Q async; Ref*refs; Node*nx; };
struct Txn{ Work w; Thread*from; Txn*fparent; Proc*to; Thread*tot; Txn*tparent; Buf*b; Node*node; u32 code,flags,euid,pid,rpid; u64 token,ftoken,sec; int nfd; bool reply,need; Txn*next; };
struct Thread{ Work wq; Proc*p; u64 tp; u32 ev; u32 looper; Q todo; Txn*stack; bool waiting,procwork,deferred; Work done; u32 ndone; u32 err; u32 pad; u64 token,ftoken; u32 rpid; u32 otid; u64 otoken,oftoken; Thread*nx; };   // token: of the caller being served; otoken: this thread's own, if it has set one

struct Proc{ u32 pid; int ctx; bool used,dead; u32 euid; u64 ubase,size; u64 cap; Q todo; Work waiting; int nwait,maxth,started,requested; Buf*bufs; Thread*th[64]; u32 nexth; u32 pins; char label[96]; int idx; u64 freeasync; Death*told; };
struct Perm{ u32 token; u32 bits[64]; Perm*nx; };
struct Exec{ u32 pid; bool ns; Ids ids; };
struct Net{ u32 ids,up,addr,link; u64 l[256]; };                        // the pretended interfaces, a bit each: switched on, has its address, logged in; and who listens (net.cc)
struct Task{ u32 pid,uid,gid; char ctx[96]; };                         // who a process says it is, for those who ask the socket
template<class T> struct Slab{ T*free; u32 top; };
enum{ MAXPROC=1024 }; constexpr u64 BUFSZ=4ul<<20;
// qos: the importance a thread has asked for, plus 1, by its number; was: its nice value before
#include "mnt.h"
struct Arena{ u64 magic; Lock l; Lock perm_l; u32 pi_ok; u32 ready; Node*mgr[3]; u32 mgruid[3];
  Slab<Thread> sth; Slab<Node> snode; Slab<Ref> sref; Slab<Txn> stxn; Slab<Buf> sbuf; Slab<Death> sdeath; Slab<Perm> sperm;
  Node*nh[8192]; Ref*rh[16384]; Ref*rn[16384]; Perm*perm[1024]; Exec exec[4096]; u32 boot_pid,init_pid; Task task[8192]; u8 qos[65536]; i8 was[65536]; Net net; u32 gm_l; GMounts gm; Proc proc[MAXPROC]; };
#define A ((Arena*)ARENA)
constexpr u64 OFF_TH=16ul<<20,OFF_NODE=64ul<<20,OFF_REF=128ul<<20,OFF_TXN=256ul<<20,OFF_BUF=320ul<<20,OFF_DEATH=384ul<<20,OFF_PERM=448ul<<20,OFF_DATA=512ul<<20,ARENA_SIZE=OFF_DATA+MAXPROC*BUFSZ;
static_assert(sizeof(Arena)<OFF_TH);
template<class T> constexpr u64 slab_off(); 
#define SL(T,m,o) template<> constexpr u64 slab_off<T>(){ return o; } static inline Slab<T>&slab_of(T*){ return A->m; }
SL(Thread,sth,OFF_TH) SL(Node,snode,OFF_NODE) SL(Ref,sref,OFF_REF) SL(Txn,stxn,OFF_TXN) SL(Buf,sbuf,OFF_BUF) SL(Death,sdeath,OFF_DEATH) SL(Perm,sperm,OFF_PERM)
template<class T> T*anew(){ auto&s=slab_of((T*)0); T*t=s.free; if(t)s.free=*(T**)t; else t=(T*)(ARENA+slab_off<T>())+s.top++; memset((void*)t,0,sizeof(T)); return t; }   // under the lock
template<class T> void adel(T*t){ auto&s=slab_of((T*)0); *(T**)t=s.free; s.free=t; }
void arena_attach(); void task_note(); Task*task_find(u32 pid); void ctx_pending(); bool arena_have(); u32 mypid(); extern int arena_fd_();
bool binder_ioctl(u64 fd,u32 cmd,u64 arg,i64&r); i64 binder_mmap(u64*x,bool&mine); i64 binder_open(int ctx,int fl); void binder_died(u32 pid); void binder_show(); bool arena_look();
