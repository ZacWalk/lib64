#ifndef LIB64_ROMS_H
#define LIB64_ROMS_H

/* lib64 by Zac Walker
 *
 * The ROM images lib64 ships, from the target lib64::roms, which a host links beside lib64::lib64 when it does not bring
 * ROMs of its own. The images belong to their copyright holders and are not covered by lib64's licence.
 */

#include "lib64/machine.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* The Commodore 64's KERNAL, BASIC V2 and character ROMs, as static bytes that never change and live as long as the
   program: what a c64_config's roms take. */
c64_roms c64_roms_builtin(void);

#ifdef __cplusplus
}
#endif

#endif
