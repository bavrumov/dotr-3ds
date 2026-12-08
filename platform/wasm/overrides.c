/* Replacements for the decomp functions listed in platform/overrides.txt. */
#include "platform.h"

/* RhModel_Draw (0x20f4e0, render-files.md): headless, nothing is drawn; the packet cursor comes
 * back unchanged, as when the model is culled. */
void *RhModel_Draw(void *cursor, void *draw)
{
    (void)draw;
    return cursor;
}
