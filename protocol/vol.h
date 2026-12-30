// Volume: what msh_follow (drivers/helpers/follow.c) sends to Android (native/screen.cc -> Main.java)
// over MSHDISP after a D_VOL header. Android -> HarmonyOS writes go to /dev/msh/volume atomically as
// "<session> <seq> <value> <mute>\n".
#pragma once

#define VOL_MSHDISP "/dev/unix/socket/mshdisp"
#define VOL_D_TYPE  18u
#define VOL_D_HEAD  56u
#define LIGHT_D_TYPE 15u
#define LIGHT_FULL   57284u

enum { VOL_READY = 1, VOL_ACK = 2, VOL_CHANGED = 3, VOL_ERROR = 4 };

struct VolMsg {
  __UINT32_TYPE__ kind;
  __UINT32_TYPE__ session;
  __UINT32_TYPE__ seq;
  __INT32_TYPE__  min;
  __INT32_TYPE__  max;
  __INT32_TYPE__  value;
  __UINT32_TYPE__ mute;
  __UINT32_TYPE__ pad;
};
