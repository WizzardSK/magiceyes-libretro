/* Stand-in for the GPH SDK's SDL_wiz_dev.h / pollux_fb_cfg.h, for building the OpenPandora
   shim (fakesdl.c -DME_STOCK_SDL) against stock SDL 1.2 headers. Pandora games never call the
   Pollux framebuffer extensions, so these only have to compile: the field set is what fakesdl.c
   touches, NOT the Pollux ABI. The Wiz/Caanoo shim keeps building with the real SDK headers. */
#ifndef ME_SDL_WIZ_DEV_H
#define ME_SDL_WIZ_DEV_H
#include "SDL_stdinc.h"
typedef struct { unsigned int mode; } FB_TVCONF;
typedef struct {
    unsigned int FourCC, Width, Height, Address, VideoDev;
    unsigned int LuAddr, LuStride, LuOffset, CbAddr, CbStride, CbOffset, CrAddr, CrStride, CrOffset;
} FB_VMEMINFO;
typedef struct {
    unsigned int FourCC, ColorKey, SrcWidth, SrcHeight, DstWidth, DstHeight;
    int Left, Top, Right, Bottom;
} FB_VIDEO_CONF;
typedef struct { unsigned int r, g, b; } FB_RGBSET;
int SDL_WizDevIfInit(Uint32 init);
int SDL_WizDevIfQuit(void);
#endif
