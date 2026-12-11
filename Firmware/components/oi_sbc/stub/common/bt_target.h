// Stand-in for Bluedroid's common/bt_target.h when the OI SBC decoder is built outside the stack (oi_sbc component)
#pragma once
#ifndef FALSE
#define FALSE 0
#endif
#ifndef TRUE
#define TRUE (!FALSE)
#endif
#define SBC_DEC_INCLUDED TRUE
