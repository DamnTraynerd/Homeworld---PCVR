/* PC VR build version - see main.h and CHANGELOG-PCVR.md. Bump with every
   build handed out. Kept in its own header so a bump recompiles only the
   files that show it. */
#ifndef ___PCVRVERSION_H
#define ___PCVRVERSION_H
#if defined(HW_ENABLE_VR) && !defined(HW_VR_GL4ES)
#define HW_PCVR_VERSION             "0.15.1"
#endif
#endif
