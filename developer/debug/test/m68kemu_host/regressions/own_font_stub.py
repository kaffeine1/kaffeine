# Copyright (C) 2026, The AROS Development Team. All rights reserved.
"""For fixtures that take RastPort code and have only fonts the program opened."""

OWN_FONT_STUB = '''
/* run_own_font.py checks the fonts that a program builds itself */
#define own_font_guest(ctx, tf) ((void)(tf), 0U)
#define m68k_font_in(ctx, mf) ((struct TextFont *)shadow_lookup(ctx, mf))
#define own_fonts_free(ctx) ((void)(ctx))
'''
