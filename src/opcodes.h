#ifndef C64_SRC_OPCODES_H
#define C64_SRC_OPCODES_H

/* lib64 by Zac Walker
 *
 * 6502 opcode table: one entry per byte value giving the instruction length, mnemonic and addressing-mode name. Used by
 * the assembler and by the CPU core (opcodes.c).
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

typedef struct c64_opcode
{
	const char* byte;            /* hex string (informational) */
	uint8_t length;              /* instruction length in bytes; 0 marks a JAM/KIL */
	const char* name;            /* mnemonic, e.g. "LDA" ("UNDEFINED" for illegals) */
	const char* addressing_mode; /* e.g. "$absolute,X", "#immediate", "relative" */
} c64_opcode;

extern const c64_opcode c64_opcodes[256];

#ifdef __cplusplus
}
#endif

#endif
