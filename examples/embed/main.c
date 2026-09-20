#include "lib64/machine.h"

#include <stdio.h>
#include <stdlib.h>

enum
{
	FRAMES = 3,
	SAMPLE_RATE = 48000,
	FRAME_SAMPLES = 2048,
	RESULT_ADDRESS = 0x0200,
	RESULT_VALUE = 42,
	BORDER_COLOR = 6
};

static uint32_t pixels[C64_FRAME_WIDTH * C64_FRAME_HEIGHT];

/* This example's reset vector points to a JMP $C000, not to a Commodore ROM. */
static const uint8_t kernal[C64_KERNAL_ROM_SIZE] = {[0] = 0x4C,
                                                    [1] = 0x00,
                                                    [2] = 0xC0,
                                                    [0x1FFC] = 0x00,
                                                    [0x1FFD] = 0xE0};
static const uint8_t basic[C64_BASIC_ROM_SIZE] = {0};
static const uint8_t characters[C64_CHARACTER_ROM_SIZE] = {0};

static void* host_alloc(void* ctx, size_t size)
{
	(void)ctx;
	return malloc(size);
}

static void host_free(void* ctx, void* p, size_t size)
{
	(void)ctx;
	(void)size;
	free(p);
}

static dd_status run(c64_machine* machine)
{
	/* At $C000: store 42 at $0200, set the VIC border to blue, then loop. load_prg copies these bytes. */
	static const uint8_t prg[] = {0x00,         0xC0, 0xA9, RESULT_VALUE, 0x8D, 0x00, 0x02, 0xA9,
	                              BORDER_COLOR, 0x8D, 0x20, 0xD0,         0x4C, 0x0A, 0xC0};
	const dd_image_slice picture = {.pixels = (uint8_t*)pixels,
	                                .stride = 4 * C64_FRAME_WIDTH,
	                                .width = C64_FRAME_WIDTH,
	                                .height = C64_FRAME_HEIGHT,
	                                .format = DD_PIXEL_BGRX8};
	int16_t samples[FRAME_SAMPLES];
	size_t total = 0;
	dd_status status = c64_machine_set_picture(machine, picture);
	if (status != DD_OK)
	{
		return status;
	}
	status = c64_machine_load_prg(machine, dd_view_u8_make(prg, sizeof prg));
	if (status != DD_OK)
	{
		return status;
	}
	c64_machine_set_audio_sample_rate(machine, SAMPLE_RATE);
	c64_machine_set_audio_enabled(machine, true);
	for (int frame = 0; frame < FRAMES; ++frame)
	{
		size_t count = 0;
		c64_machine_exec_frame(machine);
		status = c64_machine_generate_audio(machine, (dd_slice_i16){samples, FRAME_SAMPLES}, &count);
		if (status != DD_OK)
		{
			return status;
		}
		total += count; /* A host would submit samples[0..count) to its audio device here. */
	}
	if (c64_machine_peek(machine, RESULT_ADDRESS) != RESULT_VALUE || pixels[0] != c64_palette[BORDER_COLOR] ||
	    total == 0)
	{
		fputs("The emulated program, picture or audio did not run as expected.\n", stderr);
		return DD_CHANGED;
	}
	printf("Emulated %d frames, produced %zu samples, and stored %d at $0200.\n", FRAMES, total, RESULT_VALUE);
	return DD_OK;
}

int main(void)
{
	const dd_allocator alloc = {host_alloc, host_free, NULL};
	const c64_config config = {
		.roms = {{kernal, sizeof kernal}, {basic, sizeof basic}, {characters, sizeof characters}}};
	c64_machine* machine = NULL;
	dd_status status = c64_machine_create(&config, &alloc, &machine);
	if (status == DD_OK)
	{
		status = run(machine);
		c64_machine_destroy(machine, &alloc);
	}
	if (status != DD_OK)
	{
		fprintf(stderr, "lib64 example failed (dd_status %d).\n", (int)status);
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}
