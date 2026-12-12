/* Ta_ManageDestroyEffect (listed in platform/overrides.txt): the decomp's own body, for overlay
 * effects that are not run. It waits for each destroy effect it started to report status 2 (the
 * moment a unit is hit) while still in use, then starts the next one. The port does not run
 * overlay code: an effect ends on its first call (the pool then never creates it), so status 2
 * never came and destroy effects (effect 21 and its kind, after an equip or a spell) waited for
 * ever. Here an effect that is no longer in use counts as having reached that moment; one still
 * running reports its own status. ePos (set to -1 once handled) keeps it to once per effect. */
#include "platform.h"
extern int SzEffect_IsUse(int index);
extern int SzEffect_GetStatus(int index);
/* The names are replaced for the whole included file, its header's declarations included. */
int fx_is_use(int index)
{
    (void)index;
    return 1;
}
int fx_status(int index)
{
    return SzEffect_IsUse(index) == 0 ? 2 : SzEffect_GetStatus(index);
}
#define SzEffect_IsUse fx_is_use
#define SzEffect_GetStatus fx_status
#include "src/ee/effect_seqs/func_0025f400.c"
