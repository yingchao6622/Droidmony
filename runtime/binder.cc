// Binder for HarmonyOS between ordinary processes: queues, objects and buffers live in the shared arena, threads sleep on futexes.
// A message is copied once, by its sender, into the buffer the receiver has mapped. Open files travel over a socket. Written from the
// public interface (linux/android/binder.h) and from msh's own kernel additions (kernel/ohos/apply.py: tokens of the caller).
#include "arena.h"
i64 fwait(u32*w,u32 v,i64 ns){ u64 ts[2]={(u64)ns/1000000000,(u64)ns%1000000000}; return sc(N_futex,(u64)w,0,v,ns<0?0:(u64)ts); }
void fwake(u32*w,int n){ sc(N_futex,(u64)w,1,n); }
static void lock_fb(Lock&l,u32 me){ for(int i=0;;i++){ u32 z=0; if(__atomic_compare_exchange_n(&l.w,&z,me,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))return; if(i<100){ asm volatile("yield"); continue; }
    u32 o=z&0x3fffffffu; if(!(z&0x80000000u)&&!__atomic_compare_exchange_n(&l.w,&z,o|0x80000000u,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED))continue;
    u32 mw=me|0x80000000u; /* others may sleep beside this one, and the owner wakes only one: who has slept wakes the next, whether there is one or not */ if(fwait(&l.w,o|0x80000000u,20000000)==-110&&l.w==(o|0x80000000u)&&sc(N_kill+1,o,0)==-3){ u32 w=o|0x80000000u; if(__atomic_compare_exchange_n(&l.w,&w,mw,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))return; } } }  // its owner was killed: take it over
// Mode is chosen once by msh -d in A->pi_ok and never changed at runtime, so PI and non-PI waiters can never mix.
void lock(Lock&l){ static_assert(sizeof(u32)==4); u32 me=(u32)sc(N_gettid)&0x3fffffffu; u32 z=0;
  if(__atomic_compare_exchange_n(&l.w,&z,me,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))return;
  if(!A->pi_ok){ lock_fb(l,me); return; }
  for(;;){
    i64 r=sc(N_futex,(u64)&l.w,6,0,0); // FUTEX_LOCK_PI
    if(r==0)return;
    if(r==-EINTR||r==-EAGAIN)continue;
    // Handle dead owner (ESRCH): kernel may still leave FUTEX_OWNER_DIED (bit 30) on l.w
    if(r==-3){
      u32 cur=__atomic_load_n(&l.w,__ATOMIC_RELAXED);
      u32 o=cur&0x3fffffffu;
      if(o&&sc(N_kill+1,o,0)==-3){
        u32 next=me|(cur&0x80000000u);
        if(__atomic_compare_exchange_n(&l.w,&cur,next,false,__ATOMIC_ACQUIRE,__ATOMIC_RELAXED))return;
      }
      continue;
    }
    asm volatile("yield");
  } }
void unlock(Lock&l){ u32 me=(u32)sc(N_gettid)&0x3fffffffu;
  if(A->pi_ok){
    u32 exp=me;
    if(__atomic_compare_exchange_n(&l.w,&exp,0,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED))return;
    for(;;){
      i64 r=sc(N_futex,(u64)&l.w,7,0,0); // FUTEX_UNLOCK_PI
      if(r==0)return;
      if(r==-EINTR)continue;
      // Never blindly zero a PI futex word if waiters may be sleeping in the kernel
      if(r==-EPERM||r==-EINVAL){
        u32 cur=__atomic_load_n(&l.w,__ATOMIC_RELAXED);
        if(!(cur&0x80000000u)&&__atomic_compare_exchange_n(&l.w,&cur,0,false,__ATOMIC_RELEASE,__ATOMIC_RELAXED))return;
      }
      asm volatile("yield");
      return;
    }
  }
  if(__atomic_exchange_n(&l.w,0,__ATOMIC_RELEASE)&0x80000000u)fwake(&l.w,1); }
static inline u64 tls(){ u64 v; asm("mrs %0,tpidr_el0":"=r"(v)); return v; }

struct Bwr{ u64 wsize,wdone,wbuf,rsize,rdone,rbuf; };
struct Td{ u64 target,cookie; u32 code,flags; u32 pid,euid; u64 dsize,osize,data,offs; };
struct Obj{ u32 type,flags; u64 h,cookie; };
enum{ T_BINDER=0x73622a85,T_WBINDER=0x77622a85,T_HANDLE=0x73682a85,T_WHANDLE=0x77682a85,T_FD=0x66642a85,T_FDA=0x66646185,T_PTR=0x70742a85 };
#define IO(d,n,s) ((u32)(d)<<30|(u32)(s)<<16|0x7200u|(n))
#define IOC(d,n,s) ((u32)(d)<<30|(u32)(s)<<16|0x6300u|(n))
#define IOB(d,n,s) ((u32)(d)<<30|(u32)(s)<<16|0x6200u|(n))
enum:u32{ BR_ERROR=IO(2,0,4),BR_OK=IO(0,1,0),BR_TRANSACTION=IO(2,2,64),BR_TRANSACTION_SEC=IO(2,2,72),BR_REPLY=IO(2,3,64),BR_DEAD_REPLY=IO(0,5,0),BR_COMPLETE=IO(0,6,0),BR_INCREFS=IO(2,7,16),BR_ACQUIRE=IO(2,8,16),BR_RELEASE=IO(2,9,16),BR_DECREFS=IO(2,10,16),BR_NOOP=IO(0,12,0),BR_SPAWN=IO(0,13,0),BR_DEAD_BINDER=IO(2,15,8),BR_CLEAR_DONE=IO(2,16,8),BR_FAILED=IO(0,17,0),
 BC_TRANSACTION=IOC(1,0,64),BC_REPLY=IOC(1,1,64),BC_FREE=IOC(1,3,8),BC_INCREFS=IOC(1,4,4),BC_ACQUIRE=IOC(1,5,4),BC_RELEASE=IOC(1,6,4),BC_DECREFS=IOC(1,7,4),BC_INCREFS_DONE=IOC(1,8,16),BC_ACQUIRE_DONE=IOC(1,9,16),BC_REGISTER=IOC(0,11,0),BC_ENTER=IOC(0,12,0),BC_EXIT=IOC(0,13,0),BC_REQ_DEATH=IOC(1,14,12),BC_CLR_DEATH=IOC(1,15,12),BC_DEAD_DONE=IOC(1,16,8),BC_TRANSACTION_SG=IOC(1,17,72),BC_REPLY_SG=IOC(1,18,72) };
enum{ W_TXN=1,W_DONE,W_NODE,W_DEAD,W_CLEARED,W_WAIT };
enum{ L_REG=1,L_ENTER=2 };

// ---- this process ---- forgotten in a forked child (the page is wiped), which then is a new binder process, as with the real driver
struct Local{ u32 pid; Proc*p[3]; int fd[3]; int sock; Lock fl; struct{ u64 id; int fd; }in[1024]; }; static Local*L_;
static Local*loc(){ if(!L_){ const u64 sz=(sizeof(Local)+4095)&~4095ul; i64 m=sc(N_mmap,0,sz,3,0x22,-1,0); sc(233,m,sz,18); u64 z=0; if(!__atomic_compare_exchange_n((u64*)&L_,&z,(u64)m,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))sc(N_munmap,m,sz); } if(!L_->pid)L_->pid=(u32)sc(N_getpid); return L_; }
static int procs_new(int ctx,u32 pid){ for(int i=0;i<MAXPROC;i++){ Proc&p=A->proc[i]; if(p.used)continue; memset(&p,0,sizeof p); p.used=true; p.idx=i; p.pid=pid; p.ctx=ctx; p.euid=ids.e; p.todo.init(); p.waiting.n=p.waiting.p=&p.waiting; p.nexth=1; memcpy(p.label,ids.ctx,96); return i; } return -1; }
struct Sun2{ u16 fam; char p[108]; }; static int sname(u32 pid,int ctx,Sun2&s){ s.fam=1; char*w=s.p; *w++=0; const char*a="msh-binder-"; while(*a)*w++=*a++; u64 v=(u64)pid*4+ctx; u64 inst=A->magic; for(int k=0;k<2;k++){ for(int i=0;i<16;i++)*w++="0123456789abcdef"[(k?inst:v)>>(60-4*i)&15]; } return w-(char*)&s; }
// An open binder is known by its odd size, not by its number: programs open it more than once, close it, and the number then belongs to something else.
static const u64 BSIZE=0x6d73686264720ul; static int ctx_real(int fd){ u32 st[32]; if(sc(N_fstat,fd,(u64)st))return -1; u64 z=((u64*)st)[6]-BSIZE; return z<3?(int)z:-1; }
bool arena_have(); i64 binder_open(int ctx,int fl){ if(!arena_have())return -ENOENT; Local*l=loc(); i64 fd=sc(N_memfd,(u64)"binder",(fl&02000000)?1:0); if(fd<0)return fd; sc(N_ftruncate,fd,BSIZE+ctx); lock(A->l); if(!l->p[ctx]){ int i=procs_new(ctx,l->pid); if(i>=0)l->p[ctx]=&A->proc[i]; } unlock(A->l); if(!l->p[ctx])return -ENOMEM; l->fd[ctx]=(int)fd; void watch_me(u32); watch_me(l->pid); return fd; }
static int ctx_of(u64 fd){ Local*l=loc(); int n=0,c=-1; for(int i=0;i<3;i++)if(l->p[i]){ n++; c=i; } if(n<2)return c; int k=ctx_real((int)fd); return k>=0&&l->p[k]?k:-1; }
i64 binder_mmap(u64*x,bool&mine){ mine=false; if(!L_||!L_->pid||(int)x[4]<0)return 0; int i=ctx_real((int)x[4]); if(i>=0&&L_->p[i]){ mine=true; int sock_of(Proc*,int); sock_of(0,0); /* files for us may come as soon as others see the buffer */ Proc*p=L_->p[i]; u64 n=x[1]; if(n>BUFSZ)n=BUFSZ; int f=arena_fd_(); i64 r=sc(N_mmap,x[0],n,1,1|(x[3]&0x100010),f,OFF_DATA+p->idx*BUFSZ); sc(N_close,f); if(r<0&&r>-4096)return r; lock(A->l); p->ubase=r; p->size=n; p->freeasync=n/2; Buf*b=anew<Buf>(); b->freed=true; b->size=n; p->bufs=b; unlock(A->l); return r; } return 0; }

static void tdone(Thread*t){ if(t->done.n)t->ndone++; else qadd(t->todo,&t->done); } // several messages can be sent before the first "sent" is read
static Thread*me(Proc*p){ u64 t=tls(); Thread**h=&p->th[(t>>12^t>>6)&63]; for(Thread*x=*h;x;x=x->nx)if(x->tp==t)return x; Thread*x=anew<Thread>(); x->p=p; x->tp=t; x->todo.init(); x->done.type=W_DONE; x->nx=*h; *h=x; return x; }
// A thread's own tokens end with it (a later thread can get the same address); one that has set none has its process'. A call always carries the sender's own, never that of the caller it is just serving.
static void own(Thread*t){ if((t->otoken||t->oftoken)&&t->otid!=(u32)sc(N_gettid))t->otoken=t->oftoken=0; }
static void wake(Thread*t){ __atomic_fetch_add(&t->ev,1,__ATOMIC_RELEASE); fwake(&t->ev); }
static void wake_proc(Proc*p){ Work*w=p->waiting.n; if(w!=&p->waiting){ Thread*t=(Thread*)w; qdel(&t->wq); t->waiting=false; p->nwait--; wake(t); } }
static u32 hsh(u64 a,u64 b){ u64 x=(a*0x9e3779b97f4a7c15ul)^(b*0xc2b2ae3d27d4eb4ful); return (u32)(x>>40); }
static Node*node_get(Proc*p,u64 ptr,u64 cookie,u32 fl,bool make){ Node**h=&A->nh[hsh((u64)p,ptr)&8191]; for(Node*n=*h;n;n=n->nx)if(n->p==p&&n->ptr==ptr)return n; if(!make)return 0; Node*n=anew<Node>(); n->p=p; n->ptr=ptr; n->cookie=cookie; n->fds=fl&0x100; n->secctx=fl&0x1000; n->async.init(); n->w.type=W_NODE; n->nx=*h; *h=n; return n; }
static void node_gone(Node*n){ Node**h=&A->nh[hsh((u64)n->p,n->ptr)&8191]; while(*h&&*h!=n)h=&(*h)->nx; if(*h)*h=n->nx; if(n->w.n)qdel(&n->w); adel(n); }
// The owner hears of the first and of the last reference others hold. The first one, made by sending the object, is told to the sending thread itself, before
// anything else it reads: until then only that thread's own reference keeps the object alive. The last one is not told before the owner has said "done" to the first.
// Weak references are told apart from strong ones: as long as a stranger holds even a weak one, the owner must keep the counter of the object, whose address is the node's name.
static bool wanted(Node*n){ return n->strong>0||n->pend; }
static bool wantedw(Node*n){ return wanted(n)||n->refs||n->weak>0||n->pendw; }
static void node_note(Node*n,Thread*by=0){ if(!n->p||n->p->dead)return; bool s=wanted(n),w=wantedw(n); if(by&&((s&&!n->told)||(w&&!n->toldw))){ if(n->w.n)qdel(&n->w); qadd(by->todo,&n->w); return; } if(n->w.n)return; if(s!=n->told||w!=n->toldw){ qadd(n->p->todo,&n->w); wake_proc(n->p); } }
static void node_left(Node*n){ if(n->p)node_note(n); else if(!n->refs&&n->strong<=0)adel(n); } // somebody let go of it
static Ref*ref_h(Proc*p,u32 h){ for(Ref*r=A->rh[hsh((u64)p,h)&16383];r;r=r->nh)if(r->p==p&&r->h==h)return r; return 0; }
static Ref*ref_for(Proc*p,Node*n){ u32 k=hsh((u64)p,(u64)n)&16383; for(Ref*r=A->rn[k];r;r=r->nn)if(r->p==p&&r->node==n)return r; Ref*r=anew<Ref>(); r->p=p; r->node=n; bool mgr=n==A->mgr[p->ctx]; if(mgr)r->h=0; else { u32 h=p->nexth; while(ref_h(p,h)||!h)h++; r->h=h; p->nexth=h+1; } r->nn=A->rn[k]; A->rn[k]=r; Ref**q=&A->rh[hsh((u64)p,r->h)&16383]; r->nh=*q; *q=r; r->pn=n->refs; n->refs=r; return r; }
static void ref_gone(Ref*r){ Ref**q=&A->rn[hsh((u64)r->p,(u64)r->node)&16383]; while(*q&&*q!=r)q=&(*q)->nn; if(*q)*q=r->nn; q=&A->rh[hsh((u64)r->p,r->h)&16383]; while(*q&&*q!=r)q=&(*q)->nh; if(*q)*q=r->nh; q=&r->node->refs; while(*q&&*q!=r)q=&(*q)->pn; if(*q)*q=r->pn; if(r->h&&r->h<r->p->nexth)r->p->nexth=r->h; if(r->death){ if(r->death->w.n)qdel(&r->death->w); if(r->death->sent)r->death->orphan=true; else adel(r->death); } adel(r); }
static void ref_put(Ref*r,bool strong){ Node*n=r->node; if(strong){ if(r->strong>0&&--r->strong==0)n->strong--; } else if(r->weak>0)r->weak--; if(r->strong<=0&&r->weak<=0)ref_gone(r); node_left(n); }
static void ref_inc(Ref*r,bool strong,Thread*by=0){ if(strong){ if(r->strong++==0){ r->node->strong++; node_note(r->node,by); } } else { r->weak++; node_note(r->node,by); } }
static u8*bdata(Proc*p,Buf*b){ return (u8*)(ARENA+OFF_DATA+p->idx*BUFSZ+b->off); }
static Buf*balloc(Proc*p,u64 n,bool async){ n=(n+15)&~15ul; if(!n)n=16; if(async&&p->freeasync<n+64)return 0; Buf*best=0; for(Buf*b=p->bufs;b;b=b->n)if(b->freed&&b->size>=n&&(!best||b->size<best->size)){ best=b; if(b->size==n)break; } if(!best)return 0; if(best->size>n){ Buf*r=anew<Buf>(); r->off=best->off+n; r->size=best->size-n; r->freed=true; r->p=best; r->n=best->n; if(r->n)r->n->p=r; best->n=r; best->size=n; } best->freed=false; best->async=async; best->t=0; best->node=0; best->dsz=best->osz=0; if(async)p->freeasync-=n+64; return best; }
static void bfree(Proc*p,Buf*b){ if(b->async)p->freeasync+=b->size+64; b->freed=true; if(b->n&&b->n->freed){ Buf*x=b->n; b->size+=x->size; b->n=x->n; if(b->n)b->n->p=b; adel(x); } if(b->p&&b->p->freed){ Buf*x=b->p; x->size+=b->size; x->n=b->n; if(x->n)x->n->p=x; adel(b); } }
// gives back what the objects in a buffer hold
static void release_objs(Proc*p,Buf*b){ u8*d=bdata(p,b); u64*o=(u64*)(d+((b->dsz+7)&~7ul)); for(u64 i=0;i<b->osz/8;i++){ if(o[i]+24>b->dsz)continue; Obj*x=(Obj*)(d+o[i]); if(x->type==T_BINDER||x->type==T_WBINDER){ Node*n=node_get(p,x->h,0,0,false); if(n){ if(x->type==T_BINDER)n->strong--; else n->weak--; node_note(n); } } else if(x->type==T_HANDLE||x->type==T_WHANDLE){ Ref*r=ref_h(p,(u32)x->h); if(r)ref_put(r,x->type==T_HANDLE); } } }
static void async_next(Node*n){ if(!n->async.empty()){ Work*w=n->async.h.n; qdel(w); qadd(n->p->todo,w); wake_proc(n->p); } else n->async_busy=false; }
static void buf_done(Proc*p,Buf*b){ if(b->t){ b->t->b=0; b->t=0; } release_objs(p,b); if(b->async&&b->node){ Node*n=b->node; if(n->p&&!p->dead)async_next(n); } if(b->node){ b->node->strong--; node_left(b->node); b->node=0; } bfree(p,b); }

// ---- files ---- sent with the message's number over a datagram socket; the kernel keeps them alive on the way
int sock_of(Proc*p,int ctx){ Local*l=loc(); if(l->sock)return l->sock; Sun2 s; int n=sname(l->pid,0,s); i64 f=sc(198,1,2|02000000,0); if(f<0)return -1; i64 hi=sc(25,f,1030,900); if(hi>=0){ sc(N_close,f); f=hi; } int big=4<<20; sc(208,f,1,8,(u64)&big,4); if(sc(200,f,(u64)&s,n)){ sc(N_close,f); return -1; } l->sock=(int)f; return l->sock; }
struct Msgh{ u64 name; u32 nlen,p0; u64 iov,niov,ctl,cl; u32 fl,p1; }; struct Ctl{ u64 len; int lvl,ty; int fd,pad; };
static bool fd_send(Proc*to,u64 id,int fd){ Sun2 s; int n=sname(to->pid,0,s); u64 iov[2]={(u64)&id,8}; Ctl c={20,1,1,fd,0}; Msgh m={(u64)&s,(u32)n,0,(u64)iov,1,(u64)&c,sizeof c,0,0}; static int out; int o=out; if(!o||loc()->sock==0){ o=sock_of(0,0); } if(o<0)return false; i64 r; do r=sc(211,o,(u64)&m,0); while(r==-EINTR); if(r!=8)say("msh binder: file to %d: error %d\n",(u64)to->pid,r); return r==8; }
static int fd_take(u64 id){ Local*l=loc(); lock(l->fl); int got=-1; for(auto&e:l->in)if(e.id==id){ got=e.fd; e.id=0; break; } while(got<0){ u64 k=0,iov[2]={(u64)&k,8}; Ctl c={}; Msgh m={0,0,0,(u64)iov,1,(u64)&c,sizeof c,0,0}; i64 r=sc(212,l->sock,(u64)&m,0x40000040); if(r==-EINTR)continue; if(r!=8||c.len<20)break; if(k==id){ got=c.fd; break; } bool put=false; for(auto&e:l->in)if(!e.id){ e.id=k; e.fd=c.fd; put=true; break; } if(!put)sc(N_close,c.fd); } unlock(l->fl); return got; }

static void reply_dead(Txn*t,u32 e){ Thread*f=t->from; if(f){ f->stack=t->fparent; f->err=e; wake(f); } }
static void txn_free(Txn*t){ adel(t); }
// an incoming call is over: its buffer, which the receiver may give back much later, must forget it, as the memory is used again for another message
static void in_done(Thread*th,Txn*in){ th->stack=in->tparent; if(in->b)in->b->t=0; txn_free(in); }
static void unpin(Proc*p);
static u32 transact(Proc*p,Thread*th,const Td&d,bool reply){ Proc*to=0; Thread*tt=0; Node*node=0; Txn*in=0; bool ow=!reply&&(d.flags&1);
  lock(A->l); if(reply){ in=th->stack; if(!in||in->tot!=th){ unlock(A->l); return BR_FAILED; } tt=in->from; if(!tt||tt->p->dead){ in_done(th,in); unlock(A->l); return BR_DEAD_REPLY; } to=tt->p; }
  else { if((u32)d.target){ Ref*r=ref_h(p,(u32)d.target); if(!r||r->strong<=0){ /* a weak reference does not keep the object: it may be gone */ unlock(A->l); return BR_FAILED; } node=r->node; } else node=A->mgr[p->ctx]; if(!node||!node->p||node->p->dead){ unlock(A->l); return BR_DEAD_REPLY; } to=node->p; if(!ow)for(Txn*x=th->stack;x;x=x->tot==th?x->tparent:x->fparent)if(x->from&&x->from->p==to&&x->from!=th){ tt=x->from; break; } }
  if(!to->ubase){ unlock(A->l); return BR_DEAD_REPLY; } u64 dz=(d.dsize+7)&~7ul,oz=(d.osize+7)&~7ul; int ll=!reply&&node->secctx?(int)strlen(p->label)+1:0; if(d.dsize>BUFSZ||d.osize>BUFSZ){ unlock(A->l); return BR_FAILED; } Buf*b=balloc(to,dz+oz+((ll+7)&~7),ow); if(!b){ unlock(A->l); say("msh binder: %d -> %d: no room for %d bytes\n",(u64)p->pid,(u64)to->pid,d.dsize); return BR_FAILED; }
  to->pins++; Txn*t=anew<Txn>(); if(node)node->strong++; unlock(A->l);
  u8*w=bdata(to,b); if(d.dsize)memcpy(w,(void*)d.data,d.dsize); if(d.osize)memcpy(w+dz,(void*)d.offs,d.osize); if(ll)memcpy(w+dz+oz,p->label,ll);
  int nf=0; u64*of=(u64*)(w+dz); u32 bad=0; lock(A->l); u64 done=0; for(u64 i=0;i<d.osize/8;i++,done++){ if(of[i]+24>d.dsize||(of[i]&3)){ bad=BR_FAILED; break; } Obj*x=(Obj*)(w+of[i]);
    if(x->type==T_BINDER||x->type==T_WBINDER){ Node*n=node_get(p,x->h,x->cookie,x->flags,true); Ref*r=ref_for(to,n); bool s=x->type==T_BINDER; ref_inc(r,s,th); x->type=s?T_HANDLE:T_WHANDLE; x->h=r->h; x->cookie=0; }
    else if(x->type==T_HANDLE||x->type==T_WHANDLE){ Node*n; if((u32)x->h){ Ref*r=ref_h(p,(u32)x->h); if(!r||(x->type==T_HANDLE&&r->strong<=0)){ bad=BR_FAILED; break; } n=r->node; } else n=A->mgr[p->ctx]; if(!n){ bad=BR_FAILED; break; } bool s=x->type==T_HANDLE; if(n->p==to){ x->type=s?T_BINDER:T_WBINDER; x->h=n->ptr; x->cookie=n->cookie; if(s)n->strong++; else n->weak++; node_note(n); } else { Ref*r=ref_for(to,n); ref_inc(r,s); x->h=r->h; x->cookie=0; } }
    else if(x->type==T_FD){ x->cookie=((u64)t-ARENA)<<20|(__atomic_add_fetch(&A->ready,1,__ATOMIC_RELAXED)&0xffff)<<4|1; nf++; } // a drawing with many pictures has a file for each
    else { say("msh binder: %d -> %d, call %d: object %d has the unknown type %x\n",(u64)p->pid,(u64)to->pid,(u64)d.code,i,(u64)x->type); bad=BR_FAILED; break; } }
  b->dsz=d.dsize; b->osz=bad?done*8:d.osize; b->node=node; b->t=t; if(nf&&!bad){ unlock(A->l); for(u64 i=0;i<done&&!bad;i++){ Obj*x=(Obj*)(w+of[i]); if(x->type==T_FD&&!fd_send(to,x->cookie,(int)x->h))bad=BR_FAILED; } lock(A->l); }
  if(!bad&&(to->dead||(node&&!node->p)))bad=BR_DEAD_REPLY; if(bad){ if(bad==BR_FAILED)say("msh binder: %d -> %d, call %d: refused at object %d of %d\n",(u64)p->pid,(u64)to->pid,(u64)d.code,done,d.osize/8); b->t=0; b->async=false; if(ow)to->freeasync+=b->size+64; buf_done(to,b); adel(t); if(reply&&bad==BR_DEAD_REPLY)in_done(th,in); unpin(to); unlock(A->l); return bad; } unpin(to);
  t->w.type=W_TXN; t->to=to; t->b=b; t->node=node; t->code=d.code; t->flags=d.flags; t->euid=ids.e; t->pid=t->rpid=p->pid; /* Linux hides the sender of a call without answer; HarmonyOS' kernel names it, and the picture service drops nameless drawings */ own(th); t->token=th->otoken?th->otoken:ids.token; t->ftoken=th->oftoken; t->nfd=nf; t->reply=reply; t->sec=ll?b->off+dz+oz:~0ul;
  if(reply){ tt->stack=in->fparent; in_done(th,in); qadd(tt->todo,&t->w); tdone(th); if(tt->waiting&&tt->procwork){} wake(tt); }
  else if(!ow){ t->need=true; t->from=th; t->fparent=th->stack; th->stack=t; th->deferred=true; if(tt){ qadd(tt->todo,&t->w); wake(tt); } else { qadd(to->todo,&t->w); wake_proc(to); } }
  else { tdone(th); if(node->async_busy)qadd(node->async,&t->w); else { node->async_busy=true; qadd(to->todo,&t->w); wake_proc(to); } }
  unlock(A->l); return 0; }

static i64 do_write(Proc*p,Thread*th,Bwr*b){ u8*s=(u8*)b->wbuf+b->wdone,*e=(u8*)b->wbuf+b->wsize; while(s+4<=e&&!th->err){ u32 c=*(u32*)s; u8*a=s+4; s=a+(c>>16&0x3fff); if(s>e)return -EINVAL; u64 v=0; if((c>>16&0x3fff)>=8)memcpy(&v,a,8); u32 h=(u32)v; if((c>>16&0x3fff)==4)h=*(u32*)a; switch(c){
    case BC_TRANSACTION: case BC_REPLY: case BC_TRANSACTION_SG: case BC_REPLY_SG:{ Td d; memcpy(&d,a,64); if(u32 r=transact(p,th,d,c==BC_REPLY||c==BC_REPLY_SG)){ if(c==BC_REPLY||c==BC_REPLY_SG){ lock(A->l); Txn*in=th->stack; if(in&&in->tot==th&&r==BR_FAILED){ reply_dead(in,BR_FAILED); in_done(th,in); } unlock(A->l); } /* as in the kernel: who answers learns nothing of the failure, who calls gets only the error. A second word would stay unread and end the thread's next call before it is sent; that call then goes out later, with its data long gone */ th->err=c==BC_REPLY||c==BC_REPLY_SG?BR_COMPLETE:r; } break; }
    case BC_FREE:{ lock(A->l); Buf*x=p->bufs; while(x&&(x->freed||p->ubase+x->off!=v))x=x->n; if(x)buf_done(p,x); unlock(A->l); break; }
    case BC_INCREFS: case BC_ACQUIRE: case BC_RELEASE: case BC_DECREFS:{ lock(A->l); Ref*r=ref_h(p,h); if(!r&&!h&&A->mgr[p->ctx]&&A->mgr[p->ctx]->p!=p&&(c==BC_INCREFS||c==BC_ACQUIRE))r=ref_for(p,A->mgr[p->ctx]); if(r&&c==BC_ACQUIRE&&r->strong<=0&&r->node->strong<=0)r=0; /* nobody has held it any more: it cannot be brought back, only the owner can send it again */ if(r){ if(c==BC_INCREFS||c==BC_ACQUIRE)ref_inc(r,c==BC_ACQUIRE); else ref_put(r,c==BC_RELEASE); } unlock(A->l); break; }
    case BC_INCREFS_DONE: case BC_ACQUIRE_DONE:{ lock(A->l); Node*n=node_get(p,v,0,0,false); if(n&&(c==BC_ACQUIRE_DONE?n->pend:n->pendw)){ (c==BC_ACQUIRE_DONE?n->pend:n->pendw)=false; node_note(n); } unlock(A->l); break; } case BC_REGISTER: lock(A->l); th->looper|=L_REG; if(p->requested>0){ p->requested--; p->started++; } unlock(A->l); break; case BC_ENTER: th->looper|=L_ENTER; break; case BC_EXIT: th->looper=0; break;
    case BC_REQ_DEATH: case BC_CLR_DEATH:{ h=*(u32*)a; u64 ck; memcpy(&ck,a+4,8); lock(A->l); Ref*r=ref_h(p,h); if(r){ if(c==BC_REQ_DEATH){ if(!r->death){ r->death=anew<Death>(); r->death->cookie=ck; r->death->w.type=W_DEAD; if(!r->node->p||r->node->p->dead){ qadd(p->todo,&r->death->w); wake_proc(p); } } } else if(r->death){ Death*x=r->death; r->death=0; if(x->sent)x->late=true; else { if(x->w.n)qdel(&x->w); x->w.type=W_CLEARED; if(th->looper){ qadd(th->todo,&x->w); } else { qadd(p->todo,&x->w); wake_proc(p); } } } } unlock(A->l); break; }
    // Until the one who was told of a death has said so, nobody may hear that the notice is given up: the program frees then what the teller still uses
    case BC_DEAD_DONE:{ lock(A->l); Death**q=&p->told; while(*q&&(*q)->cookie!=v)q=&(*q)->next; if(Death*x=*q){ *q=x->next; x->next=0; x->sent=false; if(x->late){ x->w.type=W_CLEARED; if(th->looper)qadd(th->todo,&x->w); else { qadd(p->todo,&x->w); wake_proc(p); } } else if(x->orphan)adel(x); } unlock(A->l); break; } default: say("msh binder: command %x\n",(u64)c); return -EINVAL; } b->wdone=s-(u8*)b->wbuf; } return 0; }

static i64 do_read(Proc*p,Thread*th,Bwr*b,bool nonblock){ u8*o=(u8*)b->rbuf,*s=o+b->rdone,*e=o+b->rsize; auto p32=[&](u32 v){ *(u32*)s=v; s+=4; }; auto p64=[&](u64 v){ memcpy(s,&v,8); s+=8; }; if(!b->rdone)p32(BR_NOOP);
  bool got=false,pw=false,first=true; for(;;){ if(th->err){ p32(th->err); th->err=0; got=true; break; }
    lock(A->l); u32 seen=__atomic_load_n(&th->ev,__ATOMIC_ACQUIRE); Work*w=0; if(th->err){ unlock(A->l); continue; }
    // As in the kernel, whether this read may take work of the whole process is decided once, before anything is read: a thread that only fetches the "sent" of a one-way call must not be given a stranger's call on top, it may hold locks that one needs.
    if(first){ pw=!th->stack&&th->looper&&th->todo.empty(); first=false; } if(!th->todo.empty())w=th->todo.h.n; else if(pw&&!p->todo.empty())w=p->todo.h.n;
    if(!w){ if(got){ unlock(A->l); break; } if(nonblock){ unlock(A->l); return -EAGAIN; } th->deferred=false; if(pw){ th->procwork=true; if(!th->waiting){ th->waiting=true; th->wq.p=&p->waiting; th->wq.n=p->waiting.n; p->waiting.n->p=&th->wq; p->waiting.n=&th->wq; p->nwait++; } } unlock(A->l);
      i64 r=0; for(int i=0;i<60&&__atomic_load_n(&th->ev,__ATOMIC_ACQUIRE)==seen;i++)asm volatile("yield"); if(__atomic_load_n(&th->ev,__ATOMIC_ACQUIRE)==seen)r=fwait(&th->ev,seen); if(th->waiting){ lock(A->l); if(th->waiting){ qdel(&th->wq); th->waiting=false; p->nwait--; } unlock(A->l); } if(r==-EINTR&&__atomic_load_n(&th->ev,__ATOMIC_ACQUIRE)==seen){ b->rdone=s-o; return -EINTR; } first=true; continue; }
    if((u64)(e-s)<80){ unlock(A->l); break; }
    if(w->type==W_NODE){ Node*n=(Node*)w; qdel(w); u64 a=n->ptr,ck=n->cookie; bool st=wanted(n),wk=wantedw(n); auto say4=[&](u32 c){ p32(c); p64(a); p64(ck); got=true; };
      if(wk&&!n->toldw){ n->toldw=n->pendw=true; say4(BR_INCREFS); } if(st&&!n->told){ n->told=n->pend=true; say4(BR_ACQUIRE); } if(!st&&n->told){ n->told=false; say4(BR_RELEASE); } if(!wk){ if(n->toldw){ n->toldw=false; say4(BR_DECREFS); } node_gone(n); } unlock(A->l); continue; }
    if(w->type==W_DONE){ qdel(w); if(th->ndone){ th->ndone--; qadd(th->todo,w); } unlock(A->l); p32(BR_COMPLETE); got=true; continue; }
    if(w->type==W_DEAD){ Death*x=(Death*)w; qdel(w); x->sent=true; x->next=p->told; p->told=x; p32(BR_DEAD_BINDER); p64(x->cookie); unlock(A->l); got=true; break; } if(w->type==W_CLEARED){ Death*x=(Death*)w; qdel(w); u64 ck=x->cookie; adel(x); unlock(A->l); p32(BR_CLEAR_DONE); p64(ck); got=true; continue; }
    Txn*t=(Txn*)w; qdel(w); Buf*bf=t->b; Td d={}; d.code=t->code; d.flags=t->flags; d.pid=t->pid; d.euid=t->euid; if(t->node){ d.target=t->node->ptr; d.cookie=t->node->cookie;  /* the news of the first reference waits for the thread that sent the object, whose own reference keeps it until then: taken away and told here, that thread could let go before this one has come to it */ } d.dsize=bf->dsz; d.osize=bf->osz; d.data=p->ubase+bf->off; d.offs=d.data+((bf->dsz+7)&~7ul); th->token=0; u64 sec=t->sec; int nf=t->nfd; bool rep=t->reply;
    if(!rep){ th->rpid=t->rpid; ((u64*)&th->token)[0]=t->token; th->ftoken=t->ftoken; } if(t->need){ t->tot=th; t->tparent=th->stack; th->stack=t; } else { bf->t=0; txn_free(t); }
    bool spawn=!rep&&p->requested==0&&p->nwait==0&&p->started<p->maxth&&(th->looper&(L_REG|L_ENTER)); if(spawn)p->requested++; unlock(A->l);
    if(nf){ u8*dd=(u8*)bdata(p,bf); u64*oo=(u64*)(dd+((d.dsize+7)&~7ul)); for(u64 i=0;i<d.osize/8;i++){ Obj*x=(Obj*)(dd+oo[i]); if(x->type==T_FD){ x->h=(u32)fd_take(x->cookie); x->cookie=0; } } }
    if(spawn)*(u32*)o=BR_SPAWN; if(sec!=~0ul){ p32(BR_TRANSACTION_SEC); memcpy(s,&d,64); s+=64; p64(p->ubase+sec); } else { p32(rep?BR_REPLY:BR_TRANSACTION); memcpy(s,&d,64); s+=64; } got=true; break; }
  b->rdone=s-o; return 0; }

// the rest of a dead process: its buffers and references; not before the last sender that is still copying into it has let go
static void proc_end(Proc*p){
    for(Buf*b=p->bufs,*nx;b;b=nx){ nx=b->n; if(!b->freed)release_objs(p,b); if(!b->freed&&b->node){ Node*n=b->node; n->strong--; if(!n->p&&!n->refs&&n->strong<=0)adel(n); else node_note(n); } adel(b); } p->bufs=0;
    for(int k=0;k<16384;k++)for(Ref*r=A->rh[k],*nx;r;r=nx){ nx=r->nh; if(r->p==p){ Node*n=r->node; if(r->strong>0)n->strong--; ref_gone(r); node_left(n); } }
    for(Death*x=p->told,*nx;x;x=nx){ nx=x->next; adel(x); } p->told=0; p->used=false; }
static void unpin(Proc*p){ if(!--p->pins&&p->dead)proc_end(p); }

// a process is gone: its services are dead, its callers get an answer, its references go back
void binder_died(u32 pid){ lock(A->l); for(int i=0;i<MAXPROC;i++){ Proc*p=&A->proc[i]; if(!p->used||p->dead||p->pid!=pid)continue; p->dead=true;
    for(int k=0;k<8192;k++)for(Node*n=A->nh[k],*nx;n;n=nx){ nx=n->nx; if(n->p!=p)continue; if(n->w.n)qdel(&n->w); while(!n->async.empty()){ Txn*t=(Txn*)n->async.h.n; qdel(&t->w); adel(t); } for(Ref*r=n->refs;r;r=r->pn)if(r->death&&!r->death->w.n){ qadd(r->p->todo,&r->death->w); wake_proc(r->p); } if(A->mgr[p->ctx]==n)A->mgr[p->ctx]=0; Node**h=&A->nh[k]; while(*h!=n)h=&(*h)->nx; *h=n->nx; n->p=0; if(!n->refs&&n->strong<=0)adel(n); }
    while(!p->todo.empty()){ Work*w=p->todo.h.n; qdel(w); if(w->type==W_TXN){ Txn*t=(Txn*)w; if(t->need)reply_dead(t,BR_DEAD_REPLY); if(t->b)t->b->t=0; adel(t); } }
    for(auto&hd:p->th)for(Thread*t=hd,*nx;t;t=nx){ nx=t->nx; while(!t->todo.empty()){ Work*w=t->todo.h.n; qdel(w); if(w->type==W_TXN){ Txn*x=(Txn*)w; if(x->need)reply_dead(x,BR_DEAD_REPLY); if(x->b)x->b->t=0; adel(x); } } for(Txn*x=t->stack;x;){ Txn*y; if(x->tot==t){ y=x->tparent; if(x->from)reply_dead(x,BR_DEAD_REPLY); if(x->b)x->b->t=0; adel(x); } else { y=x->fparent; x->from=0; } x=y; } adel(t); }
    if(!p->pins)proc_end(p); } unlock(A->l); }

// for finding out who waits for whom when everything stands still: "msh -b ROOT" from outside
static int qlen(Q&q){ int n=0; for(Work*w=q.h.n;w!=&q.h&&n<100000;w=w->n)n++; return n; }
void binder_show(){ say("lock held by %d\n",(u64)(A->l.w&0x3fffffff)); for(int i=0;i<MAXPROC;i++){ Proc*p=&A->proc[i]; if(!p->used)continue; u64 fr=0,big=0; for(Buf*b=p->bufs;b;b=b->n)if(b->freed){ fr+=b->size; if(b->size>big)big=b->size; }
    say("%d ctx %d %s%s: idle %d, started %d of %d, asked %d, waiting calls %d, room %d (largest %d), for one-way %d\n",(u64)p->pid,(u64)p->ctx,p->label,p->dead?" DEAD":"",(u64)(i64)p->nwait,(u64)(i64)p->started,(u64)(i64)p->maxth,(u64)(i64)p->requested,(u64)qlen(p->todo),fr,big,p->freeasync);
    for(auto h:p->th)for(Thread*t=h;t;t=t->nx)for(Txn*x=t->stack;x;x=x->tot==t?x->tparent:x->fparent){ if(x->from==t)say("  thread %x waits for %d (%s), call %d, %s\n",t->tp,(u64)x->to->pid,x->to->label,(u64)x->code,x->tot?"taken":"NOT TAKEN"); else if(x->tot==t)say("  thread %x serves %d, call %d\n",t->tp,(u64)(x->from?x->from->p->pid:0),(u64)x->code); else break; } } }

// ---- tokens ---- who asks, in HarmonyOS' own terms (the interface of /dev/access_token_id, see kernel/ohos/access_tokenid.c)
struct Pq{ u32 token,op; u8 yes; }; static Perm**pslot(u32 t){ return &A->perm[(t*2654435761u)>>22]; }
static i64 token_ioctl(u32 c,u64 a){ Local*l=loc(); Thread*th=0; if(l->p[0]){ lock(A->l); th=me(l->p[0]); unlock(A->l); } if(th)own(th); u32 tid=(u32)sc(N_gettid); bool first=tid==l->pid; switch(c&255){ case 1: *(u64*)a=th&&th->otoken?th->otoken:ids.token; return 0; case 3: *(u64*)a=th?th->oftoken:0; return 0; case 2: if(first||!th){ ids.token=*(u64*)a; if(th)th->otoken=0; } else { th->otoken=*(u64*)a; th->otid=tid; } return 0; case 4: if(th){ th->oftoken=*(u64*)a; th->otid=tid; } return 0;
  case 5:{ u32*d=(u32*)a; lock(A->perm_l); Perm*p=*pslot(d[0]); while(p&&p->token!=d[0])p=p->nx; if(!p){ p=anew<Perm>(); p->token=d[0]; p->nx=*pslot(d[0]); *pslot(d[0])=p; } memcpy(p->bits,d+1,256); unlock(A->perm_l); return 0; }
  case 6:{ u32 t=*(u32*)a; lock(A->perm_l); Perm**q=pslot(t); while(*q&&(*q)->token!=t)q=&(*q)->nx; if(*q){ Perm*p=*q; *q=p->nx; adel(p); } unlock(A->perm_l); return 0; }
  case 7: case 8:{ Pq*q=(Pq*)a; if(q->op>=2048)return -EINVAL; lock(A->perm_l); Perm*p=*pslot(q->token); while(p&&p->token!=q->token)p=p->nx; i64 r=p?0:(c&255)==8?-ENODATA:0; if(p){ if((c&255)==7)r=p->bits[q->op/32]>>(q->op%32)&1; else if(q->yes)p->bits[q->op/32]|=1u<<(q->op%32); else p->bits[q->op/32]&=~(1u<<(q->op%32)); } unlock(A->perm_l); return r; } } return -ENOTTY; }
bool binder_ioctl(u64 fd,u32 cmd,u64 arg,i64&r){ u32 ty=cmd>>8&255; if((ty=='A'||ty=='b')&&!arena_have())return false; if(ty=='A'){ u32 n=cmd&255; if(n<1||n>8)return false; r=token_ioctl(cmd,arg); return true; } if(ty!='b')return false;
  if(cmd==0x40086200||cmd==0x40046201||cmd==0x40086201||cmd==0xc0086202||cmd==0x40086203)return false;   // the same letter is used by the kernel's dma-bufs: sync, name, fences out and in
  Local*l=loc(); int c=ctx_of(fd); if(c<0)return false; Proc*p=l->p[c]; lock(A->l); Thread*th=me(p); unlock(A->l); r=0;
  switch(cmd&255){ case 1:{ Bwr*b=(Bwr*)arg; if(b->wsize>b->wdone)r=do_write(p,th,b); if(r){ b->rdone=0; return true; } if(b->rsize>b->rdone)r=do_read(p,th,b,false); return true; }
  case 5: p->maxth=*(int*)arg; return true; case 7: case 13:{ Obj o={}; if((cmd&255)==13)memcpy(&o,(void*)arg,24); lock(A->l); if(A->mgr[c])r=-16; else { Node*n=node_get(p,o.h,o.cookie,o.flags,true); n->strong++; n->told=n->toldw=true; n->secctx=o.flags&0x1000; A->mgr[c]=n; } unlock(A->l); return true; }
  case 8: lock(A->l); { Thread**h=&p->th[(th->tp>>12^th->tp>>6)&63]; if(!th->stack&&th->todo.empty()){ while(*h!=th)h=&(*h)->nx; *h=th->nx; if(th->done.n)qdel(&th->done); adel(th); } } unlock(A->l); return true; case 9: *(int*)arg=8; return true; case 3: case 6: case 16: return true;
  case 30: *(u64*)arg=5; return true; case 31: case 32:{ u64*o=(u64*)arg; o[0]=th->token; o[1]=th->ftoken; o[2]=o[3]=0; if((cmd&255)==32)o[4]=th->rpid; return true; } case 33: return true; case 14: case 15:{ if((cmd&255)==15&&(cmd>>16&0x3fff)==8)((u32*)arg)[1]=1; return true; } }
  if(ctx_real((int)fd)<0)return false;   // ctx_of() skips fstat when only one binder context is open; non-binder fds using magic 'b' must pass through to the kernel
  static u32 seen[8]; bool log=true; for(u32&x:seen){ u32 v=__atomic_load_n(&x,__ATOMIC_RELAXED); if(v==cmd){ log=false; break; } if(!v){ u32 z=0; if(__atomic_compare_exchange_n(&x,&z,cmd,false,__ATOMIC_RELAXED,__ATOMIC_RELAXED))break; if(z==cmd){ log=false; break; } } }
  if(log)say("msh binder: ioctl %x\n",(u64)cmd);
  r=-EINVAL; return true; }
