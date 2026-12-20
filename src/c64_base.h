#ifndef C64_BASE_H
#define C64_BASE_H

/* lib64 by Zac Walker
 *
 * What lib64's sources share beyond dd.h: the check that stops the program on a broken invariant, the view accessors
 * that stop on a bad index, the fields of a record read back from bytes, and text built into a caller's storage.
 * Internal: lib64's sources and its tests include it.
 */

#include "dd.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* ---- Stopping ----------------------------------------------------------------------------------------------- */

/* A broken invariant: a bug, never malformed input. Reports what failed and where, then stops the program. */
#ifdef __cplusplus
[[noreturn]] void c64_trap(const char* what, const char* file, int line);
#else
_Noreturn void c64_trap(const char* what, const char* file, int line);
#endif

#define C64_CHECK(condition) ((condition) ? (void)0 : c64_trap(#condition, __FILE__, __LINE__))

/* ---- Views and slices --------------------------------------------------------------------------------------- */

/* [off, off + len) of v. */
static inline dd_view_u8 c64_view_u8_sub(dd_view_u8 v, size_t off, size_t len)
{
	C64_CHECK(off <= v.len && len <= v.len - off);
	return dd_view_u8_make(v.p != NULL ? v.p + off : NULL, len);
}

/* Everything from off to the end. */
static inline dd_view_u8 c64_view_u8_from(dd_view_u8 v, size_t off)
{
	C64_CHECK(off <= v.len);
	return c64_view_u8_sub(v, off, v.len - off);
}

static inline uint8_t c64_view_u8_at(dd_view_u8 v, size_t i)
{
	C64_CHECK(i < v.len);
	return v.p[i];
}

static inline dd_slice_u8 c64_slice_u8_sub(dd_slice_u8 s, size_t off, size_t len)
{
	C64_CHECK(off <= s.len && len <= s.len - off);
	return dd_slice_u8_make(s.p != NULL ? s.p + off : NULL, len);
}

/* Copies all of src to the start of dst, which must be large enough; the two may overlap. */
static inline void c64_slice_u8_copy(dd_slice_u8 dst, dd_view_u8 src)
{
	C64_CHECK(src.len <= dst.len);
	if (src.len != 0)
	{
		memmove(dst.p, src.p, src.len);
	}
}

static inline void c64_slice_u8_fill(dd_slice_u8 dst, uint8_t value)
{
	if (dst.len != 0)
	{
		memset(dst.p, value, dst.len);
	}
}

/* ---- Records read back from bytes ---------------------------------------------------------------------------- */

/* A record held as bytes, such as the state a snapshot carries, is read a field at a time and stays bytes until it is
   checked: no bool or enum is made of what may not be one. A bool is a byte, 0 or 1. */

/* Copies the field at off in record into out, which is the field's size. */
static inline void c64_take_field(dd_slice_u8 out, dd_view_u8 record, size_t off)
{
	c64_slice_u8_copy(out, c64_view_u8_sub(record, off, out.len));
}

static inline uint8_t c64_field_u8(dd_view_u8 record, size_t off)
{
	uint8_t v = 0;
	c64_take_field(dd_slice_of(&v, sizeof v), record, off);
	return v;
}

static inline uint16_t c64_field_u16(dd_view_u8 record, size_t off)
{
	uint16_t v = 0;
	c64_take_field(dd_slice_of(&v, sizeof v), record, off);
	return v;
}

static inline uint32_t c64_field_u32(dd_view_u8 record, size_t off)
{
	uint32_t v = 0;
	c64_take_field(dd_slice_of(&v, sizeof v), record, off);
	return v;
}

static inline int32_t c64_field_i32(dd_view_u8 record, size_t off)
{
	int32_t v = 0;
	c64_take_field(dd_slice_of(&v, sizeof v), record, off);
	return v;
}

static inline int64_t c64_field_i64(dd_view_u8 record, size_t off)
{
	int64_t v = 0;
	c64_take_field(dd_slice_of(&v, sizeof v), record, off);
	return v;
}

static inline double c64_field_f64(dd_view_u8 record, size_t off)
{
	double v = 0;
	c64_take_field(dd_slice_of(&v, sizeof v), record, off);
	return v;
}

/* The offsets of a record's fields, from a table of them. */
typedef struct c64_offset_list
{
	const size_t* p;
	size_t len;
} c64_offset_list;

/* Whether the byte at base plus each offset in bools is a bool's: 0 or 1. */
static inline bool c64_fields_are_bools(dd_view_u8 record, size_t base, c64_offset_list bools)
{
	for (size_t i = 0; i < bools.len; ++i)
	{
		if (c64_field_u8(record, base + bools.p[i]) > 1)
		{
			return false;
		}
	}
	return true;
}

/* ---- Text --------------------------------------------------------------------------------------------------- */

static inline dd_string c64_string_sub(dd_string s, size_t off, size_t len)
{
	C64_CHECK(off <= s.len && len <= s.len - off);
	return dd_string_make(s.p != NULL ? s.p + off : NULL, len);
}

/* Text built into a caller's storage. What does not fit is cut, and truncated says so. p[len] is always 0 when there is
   storage at all. */
typedef struct c64_string_buf
{
	uint8_t* p;
	size_t len;
	size_t cap; /* the most text it holds: the storage's size less the terminator */
	bool truncated;
} c64_string_buf;

static inline c64_string_buf c64_string_buf_make(dd_slice_u8 storage)
{
	c64_string_buf b;
	b.p = storage.len != 0 ? storage.p : NULL; /* no room even for the terminator: nothing is ever written */
	b.len = 0;
	b.cap = storage.len != 0 ? storage.len - 1 : 0;
	b.truncated = false;
	if (b.p != NULL)
	{
		b.p[0] = 0;
	}
	return b;
}

static inline void c64_string_buf_add(c64_string_buf* b, dd_string s)
{
	size_t take = s.len;
	if (take > b->cap - b->len)
	{
		take = b->cap - b->len;
		b->truncated = true;
	}
	if (take != 0)
	{
		memcpy(b->p + b->len, s.p, take);
	}
	b->len += take;
	if (b->p != NULL)
	{
		b->p[b->len] = 0;
	}
}

static inline void c64_string_buf_add_u64(c64_string_buf* b, uint64_t value)
{
	uint8_t digits[20];
	size_t n = 0;
	do
	{
		digits[sizeof digits - 1 - n] = (uint8_t)('0' + value % 10);
		value /= 10;
		++n;
	} while (value != 0);
	c64_string_buf_add(b, dd_string_make(digits + sizeof digits - n, n));
}

static inline dd_string c64_string_buf_text(const c64_string_buf* b)
{
	return dd_string_make(b->p, b->len);
}

#ifdef __cplusplus
}
#endif

#endif
