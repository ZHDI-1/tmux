/* $OpenBSD$ */

/*
 * Extension checkpoint codecs: INPT (input parser), OS66 (OSC 66 text sizing),
 * IMGD / IMGP (Kitty/Sixel images).
 * Phase 1 registers clean empty stubs; Phase 2 fills full subsystem codecs.
 */

#include <sys/types.h>
#include <stdlib.h>

#include "tmux.h"
#include "restart-staging.h"

int
input_checkpoint_encode(__unused struct input_ctx *ictx, u_char **out,
    size_t *outlen)
{
	*out = NULL;
	*outlen = 0;
	return (0);
}

int
input_checkpoint_decode(__unused struct input_ctx *ictx,
    __unused const u_char *buf, __unused size_t len, __unused char **cause)
{
	return (0);
}

void
restart_codec_input_register(void)
{
}

void
restart_codec_osc66_register(void)
{
}

void
restart_codec_images_register(void)
{
}

void
restart_apply_osc66(__unused struct restart_staging *st)
{
}

void
restart_apply_images(__unused struct restart_staging *st)
{
}
