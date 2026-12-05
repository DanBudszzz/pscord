/* PSCord - linker script for the Game Base Hermes cave.
 * Copyright (C) 2026 Desstann
 * SPDX-License-Identifier: MIT
 *
 * Ported from ps5-discord-ng's caves/cave.ld (MIT, Copyright (c) 2026 geodox).
 */
SECTIONS {
    . = 0x0;
    .ctx : {
        *(.ctx)
    }
    . = ALIGN(64);
    .text : {
        *(.text*)
    }
    . = ALIGN(16);
    .rodata : {
        *(.rodata*)
    }
    . = ALIGN(16);
    .data : {
        *(.data*)
        *(.bss*)
    }
    /DISCARD/ : {
        *(.comment*)
        *(.eh_frame*)
        *(.note*)
    }
}
