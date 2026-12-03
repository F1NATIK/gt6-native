"""Opponents setting: hooks the end of f_001db4e8, which copies each race entry's driver parameters into its entry
slot (four driver holders at slot+0x68, one every 8 bytes, valid flags at slot+0x45, the active driver at slot+0x98).
The translated function is renamed and a wrapper calls core/opponents.cpp afterwards, so the AI drivers' skills can be
changed for this race only, after the race setup has written its own values.

Also wraps f_001d8904, which adds an entry, to keep its car argument for that call.

usage: patch_ai_opponents.py <generated ppu_f003.cpp> <out .cpp>"""
import sys

src, out = sys.argv[1], sys.argv[2]
text = open(src, encoding='utf-8').read()
head = 'void f_001db4e8(PPUContext&c,u8*m){PPU_ENTER(c,0x1db4e8);'
if text.count(head) != 1:
    raise SystemExit('f_001db4e8 not found once in ' + src)
text = text.replace(head, 'static void f_001db4e8_game(PPUContext&c,u8*m){PPU_ENTER(c,0x1db4e8);')
# the wrapper goes after the renamed function's closing brace
start = text.index('static void f_001db4e8_game(')
end = text.index('\n}\n', start) + 3
wrapper = ('void opponents_entry_slot(PPUContext&c,u8*m,u32 slot, u32 car, u32 drivers);\n'
           'void f_001db4e8(PPUContext&c,u8*m){const u32 slot=(u32)c.r[3],car=(u32)c.r[5],drivers=(u32)c.r[6];f_001db4e8_game(c,m);opponents_entry_slot(c,m,slot,car,drivers);}\n')
text = text[:end] + wrapper + text[end:]
# f_001d8904(race, ?, car, ...) adds an entry: it sets the slot up (car, then drivers through f_001db4e8), so its car
# argument is kept for opponents_entry_slot, and its entry set (r3, the organizer's [+20]: [[set]+48] is the number of
# races in the series, as getMaxSeriesRace f_0009ea08 reads it).
head = 'void f_001d8904(PPUContext&c,u8*m){PPU_ENTER(c,0x1d8904);'
if text.count(head) != 1:
    raise SystemExit('f_001d8904 not found once in ' + src)
text = text.replace(head, 'static void f_001d8904_game(PPUContext&c,u8*m){PPU_ENTER(c,0x1d8904);')
start = text.index('static void f_001d8904_game(')
end = text.index('\n}\n', start) + 3
wrapper = ('extern thread_local u32 g_opponents_car, g_opponents_set;\n'
           'void f_001d8904(PPUContext&c,u8*m){g_opponents_car=(u32)c.r[5];g_opponents_set=(u32)c.r[3];f_001d8904_game(c,m);g_opponents_car=0;g_opponents_set=0;}\n')
text = text[:end] + wrapper + text[end:]
# f_001e2220 (ppu_f004, builds a race's grid) is wrapped at link time instead (-Wl,--wrap in build_ai.ps1,
# __wrap_ in core/opponents.cpp): its direct call here at 0x1d9530 isn't the route the arcade race takes.
open(out, 'w', encoding='utf-8', newline='\n').write(text)
