#ifndef DOSBOX_OUTPUT_TERMINAL_H
#define DOSBOX_OUTPUT_TERMINAL_H

#include "config.h"

#if C_TERMINAL

#include "dosbox.h"

// output API
void OUTPUT_TERMINAL_Initialize();
void OUTPUT_TERMINAL_Select();
void OUTPUT_KITTY_Select();
Bitu OUTPUT_TERMINAL_SetSize();
bool OUTPUT_TERMINAL_StartUpdate(uint8_t* &pixels, Bitu &pitch);
void OUTPUT_TERMINAL_EndUpdate(const uint16_t *changedLines);
void OUTPUT_TERMINAL_Shutdown();

// terminal-specific
void OUTPUT_TERMINAL_PollInput();

#endif

#endif /*DOSBOX_OUTPUT_TERMINAL_H*/
