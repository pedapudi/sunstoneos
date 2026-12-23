#include "gs-wire.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
  uint32_t limits[] = {48000000, 1,16,1,8,4,1,1024,1};
  uint8_t reply[20];
  /* 48 MHz / 6 / 16 = 500 kbit/s, sample at quantum 14 of 16. */
  uint32_t expected[] = {6,7,2,1,6};
  assert(gs_timing((void *)limits,500000,reply));
  assert(!memcmp(reply,expected,sizeof(reply)));
  assert(!gs_timing((void *)limits,499999,reply));
  limits[8]=0;
  assert(!gs_timing((void *)limits,500000,reply));

  struct ss_can_frame frame={.id=0x123,.flags=SS_CAN_RTR,.length=6,.data={0xee}};
  uint8_t slot[76], rtr[76]={5,0,0,0,0x23,1,0,0x40,6};
  assert(gs_encode(slot,&frame,5,1,0)==76 && !memcmp(slot,rtr,76));
  assert(gs_encode(slot,&frame,5,0,0)==20 && !memcmp(slot,rtr,20));
  uint32_t echo;
  assert(gs_decode(&frame,&echo,rtr,20,0,0));
  assert(echo==5 && frame.flags==SS_CAN_RTR && frame.length==6 && !frame.data[0]);

  uint8_t fd[76]={255,255,255,255,0x67,0x45,0x23,0x81,11,2,15,0,42,[31]=99};
  assert(!gs_decode(&frame,&echo,fd,76,0,2));
  assert(!gs_decode(&frame,&echo,fd,75,1,2));
  assert(!gs_decode(&frame,&echo,fd,20,1,2));
  assert(!gs_decode(&frame,&echo,fd,76,1,0));
  assert(gs_decode(&frame,&echo,fd,76,1,2));
  assert(frame.id==0x1234567 && frame.length==20 && frame.data[0]==42 && frame.data[19]==99);
  assert(echo==UINT32_MAX && frame.flags==(SS_CAN_EXTENDED|SS_CAN_FD|SS_CAN_ESI|SS_CAN_BRS|SS_CAN_OVERFLOW));
  frame.flags=SS_CAN_EXTENDED|SS_CAN_FD|SS_CAN_BRS;
  fd[10]=6;
  fd[0]=3;
  fd[1]=fd[2]=fd[3]=0;
  assert(!gs_encode(slot,&frame,3,0,0));
  assert(gs_encode(slot,&frame,3,1,2)==76 && !memcmp(slot,fd,76));
  assert(!gs_encode(slot,&frame,UINT32_MAX,1,0));
  puts("gs_usb timing, classic RTR, mixed mode, FD, echo and invalid transfer checks passed");
}
