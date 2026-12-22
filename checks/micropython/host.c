#define _GNU_SOURCE
#include "port.h"
#include "sunstone_obs_owner.h"
#include "sunstone_log_owner.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_us(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    return (uint64_t)t.tv_sec*1000000+t.tv_nsec/1000;
}
static volatile sig_atomic_t cancel,ctrl;
static void signal_received(int sig) { if (sig==SIGTERM) cancel=1; else ctrl=1; }
static uint64_t words[8][64],boot[64];
void os_obs_directory_lock(void) {}
void os_obs_directory_unlock(void) {}
bool os_obs_app_lifetime_ended(void) {return false;}
const char *os_obs_app_name(void) {return "fixture";}
uint64_t os_log_ticks(void) {return now_us();}
void os_log_wake_local(void) {}
int os_log_arm(struct ss_log_waiter *w,const struct ss_log_cursor *c) {(void)c; w->armed=1; return 1;}
void os_log_disarm(struct ss_log_waiter *w) {w->armed=0;}

static int fsopen(void *ctx,const char *p,unsigned flags)
{
    (void)ctx;
    int f=(flags&SS_FILE_WRITE) ? ((flags&SS_FILE_READ) ? O_RDWR : O_WRONLY) : O_RDONLY;
    if(flags&SS_FILE_CREATE) f|=O_CREAT;
    if(flags&SS_FILE_TRUNCATE) f|=O_TRUNC;
    if(flags&SS_FILE_APPEND) f|=O_APPEND;
    if(flags&SS_FILE_EXCLUSIVE) f|=O_EXCL;
    int fd=open(p+1,f,0600);
    return fd<0 ? -errno : fd;
}
static long fsread(void *ctx,int fd,uint64_t at,void *b,size_t n)
{ (void)ctx; long rc=pread(fd,b,n,at); return rc<0 ? -errno : rc; }
static long fswrite(void *ctx,int fd,uint64_t at,const void *b,size_t n)
{ (void)ctx; long rc=at==UINT64_MAX ? write(fd,b,n) : pwrite(fd,b,n,at); return rc<0 ? -errno : rc; }
static int fsclose(void *ctx,int fd) {(void)ctx;return close(fd)<0 ? -errno : 0;}
static int stat_result(struct os_file_stat *s,const struct stat *st,int rc)
{ if(rc<0)return -errno; s->directory=S_ISDIR(st->st_mode);s->size=st->st_size; return 0; }
static int fsstat(void *ctx,const char *p,struct os_file_stat *s)
{ (void)ctx;struct stat st;return stat_result(s,&st,stat(p[1]?p+1:".",&st)); }
static int fsfstat(void *ctx,int fd,struct os_file_stat *s)
{ (void)ctx;struct stat st;return stat_result(s,&st,fstat(fd,&st)); }
static const struct os_file_system fs={.open=fsopen,.read=fsread,.write=fswrite,.close=fsclose,.stat=fsstat,.fstat=fsfstat};
static int input(void) {unsigned char c; return read(0,&c,1)==1 ? c : -1;}
static size_t output(const char *s,size_t n) {ssize_t rc=write(1,s,n);return rc>0?(size_t)rc:0;}
static bool interrupt(int ch) {(void)ch;if(!ctrl)return false;ctrl=0;return true;}
static bool cancelled(void) {return cancel;}
static unsigned poll_io(unsigned flags) {return flags&4;}
static void wait_until(uint64_t until)
{
    uint64_t now=now_us();
    if(until>now) poll(NULL,0,until==UINT64_MAX ? -1 : (int)((until-now+999)/1000));
}
/* Another core publishes the same row and appends log records while the script reads them. */
static atomic_bool stop_writing;
static void *writing(void *writer)
{
    struct ss_obs_value v={.present=true,.as.i64=-3250};
    while(!atomic_load(&stop_writing)){
        for(int i=0;i<16;++i){
            (void)ss_obs_publish(writer,&(struct ss_obs_sample){10,1000,&v,1});
            (void)os_log_append(1,SS_LOG_INFO,SS_LOG_RADIO,"another core",12);
        }
        nanosleep(&(struct timespec){.tv_nsec=50000},NULL);
    }
    return NULL;
}
int main(int argc,char **argv)
{
    signal(SIGTERM,signal_received);
    signal(SIGINT,signal_received);
    struct ss_log_storage storage={&words[0][0],64,64};
    os_log_storage_init(&storage,boot,64);
    os_log_boot_append(SS_LOG_INFO,"startup");
    os_log_boot_seal();
    struct ss_obs_field fields[]={{.name="temperature",.type=SS_OBS_I64,.unit="mC",.meaning="Sensor reading"}};
    struct ss_obs_def def={.path="thermal/test",.schema={fields,1}};
    struct ss_obs_writer writer={0};
    struct ss_obs_value v={.present=true,.as.i64=-3250};
    if(os_obs_register(&def,&writer)||ss_obs_publish(&writer,&(struct ss_obs_sample){10,1000,&v,1})) return 2;
    pthread_attr_t attr;
    void *bottom;
    size_t stack;
    if(pthread_getattr_np(pthread_self(),&attr)||pthread_attr_getstack(&attr,&bottom,&stack))return 2;
    pthread_attr_destroy(&attr);
    /* Only memory below this live stack frame is mapped for GC on the host. */
    uintptr_t stack_top;
    stack=(uintptr_t)&stack_top-(uintptr_t)bottom;
    const struct ss_python_io io={&fs,"/",input,output,poll_io,interrupt,cancelled,now_us,wait_until};
    size_t bytes=256*1024;
    void *heap=malloc(bytes);
    pthread_t other;
    if(pthread_create(&other,NULL,writing,&writer))return 2;
    int rc=ss_python_run(&io,heap,bytes,&stack_top,stack,argc>1?argv[1]:NULL,argc==1);
    atomic_store(&stop_writing,true);
    pthread_join(other,NULL);
    free(heap);
    ss_obs_retire(&writer);
    return rc;
}
