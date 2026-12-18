#include "a733_rtc.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
struct model {uint32_t regs[32];uint64_t now;unsigned writes,acks,reads,roll,late;};
static int now(void *p,uint64_t *n){struct model *m=p;*n=++m->now;return 1;}
static int rd(void *p,uint32_t o,uint32_t *v)
{
 struct model *m=p;assert(o<=0x50&&!(o&3));++m->reads;
 if(m->roll&&o==0x14){m->regs[4]=2;m->regs[5]=0;m->roll=0;}
 /* late 1: one second passes during the first target write; 2: it keeps passing. */
 if(m->late==1&&o==0x14&&m->writes>=2)m->regs[5]=2;
 if(m->late==2&&o==0x14)m->regs[5]=m->writes;
 *v=m->regs[o/4];return 1;
}
static int wr(void *p,uint32_t o,uint32_t v)
{
 struct model *m=p;assert(o==0x20||o==0x24||o==0x28||o==0x2c||o==0x30);++m->writes;
 if(o==0x30){assert(v==1);++m->acks;m->regs[o/4]&=~v;}else m->regs[o/4]=v;
 return 1;
}
static struct model base(void)
{struct model m={0};m.regs[0]=0x4011;m.regs[1]=1;m.regs[4]=1;m.regs[8]=0xa5000020;m.regs[9]=0x80000000;return m;}
static void opened(struct model *m,struct a733_rtc *r)
{struct a733_rtc_ops ops={now,rd,wr};assert(a733_rtc_open(r,&ops,m,1000000));}
int main(void)
{
 struct model m=base();struct a733_rtc r={0};opened(&m,&r);
 assert(r.snapshot.initial.year==1970&&r.snapshot.initial.month==1&&r.snapshot.initial.date==1);
 assert(a733_rtc_arm(&r,2));m.regs[5]=2;m.regs[12]=1;
 assert(a733_rtc_irq(&r)&&m.acks==1&&a733_rtc_finish(&r,0));
 assert(r.state==A733_RTC_READY&&r.snapshot.alarm_seen&&!r.snapshot.cancelled);
 assert(m.regs[8]==0xa5000020&&m.regs[9]==0x80000000&&m.regs[0]==0x4011);
 m=base();r=(struct a733_rtc){0};m.regs[4]=1;m.regs[5]=0x173b3b;m.roll=1;opened(&m,&r);
 assert(r.snapshot.initial.day==2&&!r.snapshot.initial.hour);
 m=base();r=(struct a733_rtc){0};m.regs[4]=11017;opened(&m,&r);
 assert(r.snapshot.initial.year==2000&&r.snapshot.initial.month==2&&r.snapshot.initial.date==29);
 m=base();r=(struct a733_rtc){0};m.regs[4]=65535;m.regs[5]=0x173b3b;opened(&m,&r);
 assert(!a733_rtc_arm(&r,1)&&r.state==A733_RTC_RETAINED&&!m.writes);
 const unsigned inherited[]={0x28,0x2c,0x30,0x50};
 for(unsigned i=0;i<4;++i){m=base();r=(struct a733_rtc){0};m.regs[inherited[i]/4]=1;
  struct a733_rtc_ops ops={now,rd,wr};assert(!a733_rtc_open(&r,&ops,&m,1000000)&&!m.writes);}
 m=base();r=(struct a733_rtc){0};m.regs[4]=0;struct a733_rtc_ops ops={now,rd,wr};assert(!a733_rtc_open(&r,&ops,&m,1000000));
 m=base();r=(struct a733_rtc){0};opened(&m,&r);m.late=1;assert(a733_rtc_arm(&r,1)&&r.state==A733_RTC_ARMED&&m.writes==6&&
  r.snapshot.target_day==1&&r.snapshot.target_hms==3&&(m.regs[9]&0x001f3f3f)==3&&(m.regs[10]&1));
 m=base();r=(struct a733_rtc){0};opened(&m,&r);m.late=2;assert(!a733_rtc_arm(&r,1)&&r.state==A733_RTC_RETAINED&&m.writes==4&&!(m.regs[10]&1));
 m=base();r=(struct a733_rtc){0};opened(&m,&r);assert(a733_rtc_arm(&r,2));assert(!a733_rtc_irq(&r)&&!m.acks);
 m=base();r=(struct a733_rtc){0};opened(&m,&r);assert(a733_rtc_arm(&r,2));assert(a733_rtc_finish(&r,1)&&r.state==A733_RTC_READY&&r.snapshot.cancelled&&!m.acks);
 m=base();r=(struct a733_rtc){0};opened(&m,&r);assert(a733_rtc_arm(&r,2));m.regs[5]=2;m.regs[12]=1;
 assert(a733_rtc_finish(&r,1)&&r.state==A733_RTC_READY&&r.snapshot.alarm_seen&&m.acks==1);
 m=base();r=(struct a733_rtc){0};opened(&m,&r);assert(a733_rtc_arm(&r,2));m.regs[12]=1;
 assert(a733_rtc_irq(&r)&&!a733_rtc_finish(&r,0)); /* early event is not completion */
 m=base();r=(struct a733_rtc){0};opened(&m,&r);m.regs[0]^=4;assert(!a733_rtc_arm(&r,2)&&!m.writes);
 /* An alarm left armed before a reset: every combination of enable, interrupt enable and pending is disarmed and
  * read back quiet, the interrupt enable written first; an RTC already quiet is only read. The open then accepts it. */
 for(unsigned found=0;found<8;++found){
  m=base();struct a733_rtc scratch;unsigned seen=99;
  m.regs[0x28/4]=0xa0|(found&1);m.regs[0x2c/4]=0x50|(found>>1&1);m.regs[0x30/4]=found>>2&1;
  assert(a733_rtc_quiet_alarm(&scratch,&ops,&m,1000000,&seen)&&seen==found);
  assert(m.writes==(unsigned)__builtin_popcount(found)&&!((m.regs[10]|m.regs[11]|m.regs[12])&1));
  assert(m.regs[10]==0xa0&&m.regs[11]==0x50&&m.acks==(found>>2&1));
  r=(struct a733_rtc){0};m.regs[10]=m.regs[11]=0;opened(&m,&r);
 }
 /* Operations without a write are refused before any access. */
 {m=base();struct a733_rtc scratch;unsigned seen;m.regs[0x2c/4]=1;
  struct a733_rtc_ops reads={now,rd,0};assert(!a733_rtc_quiet_alarm(&scratch,&reads,&m,1000000,&seen)&&!m.reads);}
 /* A delay is any number of seconds: the alarm words hold the calendar day and the time of day of the target, so an
  * hour, a day crossing and many days ahead are written as the sum of the calendar and the delay. */
 {
  static const struct {uint32_t day,hms,delay,target_day,target_hms;} t[]={
   {1,0,11,1,0x0b},                                  /* just past the former limit of 10 s */
   {1,0x0a1e1e,3600,1,0x0b1e1e},                     /* 10:30:30 + 1 h, as hour 11 */
   {1,0x173b3a,3,2,1},                               /* 23:59:58 + 3 s crosses midnight */
   {1,0x0c0000,3*86400+5,4,0x0c0005},                /* three days and five seconds */
   {20000,0x173b3b,86400,20001,0x173b3b},
  };
  for(unsigned i=0;i<sizeof(t)/sizeof(t[0]);++i){
   m=base();r=(struct a733_rtc){0};m.regs[4]=t[i].day;m.regs[5]=t[i].hms;opened(&m,&r);
   assert(a733_rtc_arm(&r,t[i].delay)&&r.state==A733_RTC_ARMED);
   assert(r.snapshot.target_day==t[i].target_day&&r.snapshot.target_hms==t[i].target_hms);
   assert((m.regs[8]&65535)==t[i].target_day&&(m.regs[9]&0x001f3f3f)==t[i].target_hms&&(m.regs[10]&1));
  }
  /* A zero delay is no alarm; a target beyond the 16-bit day counter is refused before the alarm words are written. */
  m=base();r=(struct a733_rtc){0};opened(&m,&r);assert(!a733_rtc_arm(&r,0)&&r.state==A733_RTC_READY&&!m.writes);
  m=base();r=(struct a733_rtc){0};m.regs[4]=65535;opened(&m,&r);
  assert(!a733_rtc_arm(&r,86400)&&r.state==A733_RTC_RETAINED&&!m.writes);
 }
 puts("PASS: RTC TypeA read/alarm/retained failure and stale alarm disarm");return 0;
}
