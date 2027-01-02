/*
    Copyright (C) 2027, The AROS Development Team. All rights reserved.

    The Views of a program with the chips of a library (m68kemu_chipsview.c):
    the Copper list that MrgCop() makes of them in the program's Chip RAM,
    what LoadView() writes to the chips, and the calls that change the list.
    Included by test_chips_library.cpp, whose chips record each write.
*/

using Words = std::vector<std::pair<UWORD, UWORD>>;

enum : ULONG
{
    V_GB = 0x30000, V_VIEW = 0x31000, V_VP = 0x31100, V_VP2 = 0x31140, V_RI = 0x31200, V_RI2 = 0x31210,
    V_BM = 0x31300, V_BM2 = 0x31340, V_CM = 0x31400, V_TABLE = 0x31500, V_UCL = 0x31600, V_CL = 0x31620,
    V_CL2 = 0x31660, V_INS = 0x31700, V_INS2 = 0x31800, V_PLANES = 0x40000, V_BACK = 0x60000,
};

/* A program with its chips, its GfxBase, and a View of 320 by 200 points in 16 colours */
struct ViewProgram : Program
{
    M68KEmuContext *c = get();

    ViewProgram()
    {
        fixture_reset();
        native_port = 0;
        heap_frees = 0;
        m68k_chipset_select(c);
        c->rgn[RGN_CHIP].free = 0x70000;
        gfx_base_made = V_GB;
        c->m68k_sysbase = 0x20000;
        m68k_chipset_bus(c)->start(c);
        m68k_write16(c, V_VIEW + 12, 0x2C);
        m68k_write16(c, V_VIEW + 14, 0x81);
        m68k_write32(c, V_VIEW, V_VP);
        port(V_VP, V_RI, 320, 200);
        raster(V_RI, V_BM, V_PLANES, 40, 200, 4);
        m68k_write16(c, V_CM + 2, 16);
        m68k_write32(c, V_CM + 4, V_TABLE);
        for (ULONG i = 0; i < 32; i++)
            m68k_write16(c, V_TABLE + i * 2, (UWORD)(0x100 + i));
        m68k_chipset_bus(c)->read16(c, 0x002);     /* DMACONR is known from here on */
        fake.calls.clear();
    }
    ~ViewProgram()
    {
        m68k_chipset_close(c);
        gfx_base = gfx_base_made = 0;
    }
    void port(ULONG vp, ULONG ri, UWORD width, UWORD height)
    {
        m68k_write32(c, vp + 4, V_CM);
        m68k_write16(c, vp + 24, width);
        m68k_write16(c, vp + 26, height);
        c->mem[vp + 34] = 0x24;
        m68k_write32(c, vp + 36, ri);
    }
    void raster(ULONG ri, ULONG bm, ULONG planes, UWORD row, UWORD rows, UBYTE depth)
    {
        m68k_write32(c, ri + 4, bm);
        m68k_write16(c, bm, row);
        m68k_write16(c, bm + 2, rows);
        c->mem[bm + 5] = depth;
        for (ULONG i = 0; i < 8; i++)
            m68k_write32(c, bm + 8 + i * 4, planes + i * 0x2000);
    }
    ULONG list() { return m68k_read32(c, m68k_read32(c, V_VIEW + 4) + 4); }
    LONG merge() { return m68k_view_merge(c, V_VIEW); }
    Words words(ULONG at)
    {
        Words found;

        while (found.size() < 400)
        {
            found.emplace_back(m68k_read16(c, at), m68k_read16(c, at + 2));
            at += 4;
            if (found.back().first == 0xFFFF)
                break;
        }
        return found;
    }
    Words words() { return words(list()); }
    /* the value of the nth move to a register, or -1 */
    LONG value(UWORD reg, unsigned nth = 0)
    {
        for (auto &[a, b] : words())
            if (a == reg && !nth--)
                return b;
        return -1;
    }
};

static bool same_words(const Words &found, const Words &expected)
{
    if (found == expected)
        return true;
    for (size_t i = 0; i < std::max(found.size(), expected.size()); i++)
        std::fprintf(stderr, "%3zu: %04x %04x, expected %04x %04x\n", i,
                     i < found.size() ? found[i].first : 0, i < found.size() ? found[i].second : 0,
                     i < expected.size() ? expected[i].first : 0, i < expected.size() ? expected[i].second : 0);
    return false;
}

static bool has_words(const Words &found, const Words &part)
{
    return std::search(found.begin(), found.end(), part.begin(), part.end()) != found.end();
}

/* 320 by 200 points in four planes at line 44: what it takes, and no more */
static Words plain_view()
{
    Words list = {{0x100, 0x0200}, {0x104, 0x0024}, {0x08E, 0x2C81}, {0x090, 0xF4C1},
                  {0x092, 0x0038}, {0x094, 0x00D0}, {0x102, 0x0000}, {0x108, 0x0000}, {0x10A, 0x0000}};

    for (UWORD i = 0; i < 4; i++)
    {
        list.emplace_back(0x0E0 + i * 4, (V_PLANES + i * 0x2000) >> 16);
        list.emplace_back(0x0E2 + i * 4, (V_PLANES + i * 0x2000) & 0xFFFF);
    }
    for (UWORD i = 0; i < 16; i++)
        list.emplace_back(0x180 + i * 2, 0x100 + i);
    list.insert(list.end(), {{0x2C01, 0xFFFE}, {0x100, 0x4200}, {0xF401, 0xFFFE}, {0x100, 0x0200}, {0xFFFF, 0xFFFE}});
    return list;
}

static void test_view_list()
{
    ViewProgram p;
    const ULONG second = m68k_read32(p.c, V_GB + 50);

    check("MrgCop() succeeds", p.merge() == MCOP_OK);
    const ULONG cpr = m68k_read32(p.c, V_VIEW + 4), list = p.list();
    check("the list is in Chip RAM, in the View's LOFCprList with its length",
          cpr && list && list < p->chipset_ram && !(list & 1) && !m68k_read32(p.c, cpr) &&
          m68k_read16(p.c, cpr + 8) == plain_view().size());
    check("it shows the ViewPort and nothing around it", same_words(p.words(), plain_view()));
    check("no register is written before the View is loaded", fake.calls.empty() || fake.calls[0].op != 'w');

    fake.calls.clear();
    m68k_view_load(p.c, V_VIEW);
    check("LoadView() gives the list to the Copper and turns the DMA on",
          fake.calls.size() == 3 && call_is(0, 'w', 0, 0xDFF084, 2, list >> 16) &&
          call_is(1, 'w', 0, 0xDFF086, 2, list & 0xFFFF) && call_is(2, 'w', 0, 0xDFF096, 2, 0x8380));
    check("and the frames after it find it in GfxBase",
          m68k_read32(p.c, V_GB + 50) == list && m68k_read32(p.c, V_GB + 54) == list);

    m68k_write16(p.c, V_TABLE + 6, 0xABC);
    m68k_view_color(p.c, V_VP, 3, 0xABC);
    m68k_view_color(p.c, V_VP, 16, 0xABC);
    check("a colour changes its word in the list, one that is not there none",
          p.value(0x186) == 0xABC && p.words().size() == plain_view().size());

    p.merge();
    check("a second MrgCop() uses the same list", p.list() == list && m68k_read32(p.c, V_VIEW + 4) == cpr);

    fake.calls.clear();
    m68k_view_load(p.c, 0);
    check("LoadView(NULL) gives the Copper an empty list and no bitplanes",
          m68k_read32(p.c, V_GB + 50) == second && fake.calls.size() == 3 &&
          call_is(0, 'w', 0, 0xDFF084, 2, second >> 16) && call_is(1, 'w', 0, 0xDFF086, 2, second & 0xFFFF) &&
          call_is(2, 'w', 0, 0xDFF100, 2, 0x0200));
    m68k_view_load(p.c, V_VIEW);
    m68k_write32(p.c, V_VIEW + 4, 0);
    m68k_view_load(p.c, V_VIEW);
    check("and so does a View without a list", m68k_read32(p.c, V_GB + 50) == second);
}

static void test_view_lists()
{
    ViewProgram p;

    p.merge();
    const ULONG cpr = m68k_read32(p.c, V_VIEW + 4), list = p.list();
    m68k_write32(p.c, V_VIEW + 4, 0);
    p.merge();
    const ULONG other = m68k_read32(p.c, V_VIEW + 4);
    check("a View whose LOFCprList was cleared gets a second list", other != cpr && p.list() != list);
    m68k_view_free(p.c, V_VP);
    check("FreeCprList() leaves alone what is no list", !heap_frees);
    m68k_view_free(p.c, cpr);
    check("and frees one that is not shown", heap_frees == 2 && heap_freed == list);
    m68k_view_load(p.c, V_VIEW);
    const ULONG shown = p.list();
    m68k_view_free(p.c, other);
    check("one that is shown leaves the display first", m68k_read32(p.c, V_GB + 50) != shown && heap_freed == other);
    m68k_view_load(p.c, 0);
    check("and is freed with the next View", heap_freed == shown && !p->view_lists);

    m68k_write32(p.c, V_VIEW + 4, 0);
    p.merge();
    m68k_view_load(p.c, V_VIEW);
    const ULONG small = p.list();
    p.raster(V_RI, V_BM, V_PLANES, 40, 200, 5);
    check("a longer list replaces the one that is shown", p.merge() == MCOP_OK && p.list() != small &&
          m68k_read32(p.c, V_GB + 50) == small && heap_freed != small);
    m68k_view_load(p.c, V_VIEW);
    m68k_view_load(p.c, V_VIEW);
    check("which is freed once the Copper has left it", heap_freed == small);

    const ULONG free = p->rgn[RGN_CHIP].free;
    m68k_write32(p.c, V_VIEW + 4, 0);
    heap_empty = true;
    check("without memory MrgCop() says so", p.merge() == MCOP_NO_MEM && p->rgn[RGN_CHIP].free == free &&
          !m68k_read32(p.c, V_VIEW + 4));
    heap_empty = false;
    m68k_write32(p.c, V_VIEW, 0);
    check("and without a ViewPort that there is nothing to do", p.merge() == MCOP_NOP &&
          m68k_view_merge(p.c, p->mem_size - 17) == MCOP_NOP);
    m68k_write32(p.c, V_VIEW, V_VP);
    native_port = V_VP;
    check("a screen's ViewPort is not shown", p.merge() == MCOP_OK &&
          same_words(p.words(), {{0x100, 0x0200}, {0xFFFF, 0xFFFE}}));
    native_port = 0;
    p->screen_view = V_VIEW;
    m68k_write32(p.c, V_VIEW + 4, 0);
    check("nor is the View of the screens merged", p.merge() == MCOP_OK && !m68k_read32(p.c, V_VIEW + 4));
}

static void test_view_scroll()
{
    ViewProgram p;

    p.raster(V_RI, V_BM, V_PLANES, 44, 220, 4);
    p.merge();
    check("a wider BitMap has a modulo", p.value(0x108) == 4 && p.value(0x092) == 0x38);
    m68k_view_load(p.c, V_VIEW);
    m68k_write16(p.c, V_RI + 8, 5);
    m68k_write16(p.c, V_RI + 10, 3);
    m68k_view_scroll(p.c, V_VP);
    check("five points to the right take one word more and a delay of eleven",
          p.value(0x092) == 0x30 && p.value(0x094) == 0xD0 && p.value(0x102) == 0xBB && p.value(0x108) == 2 &&
          p.value(0x10A) == 2);
    check("three rows down move the pointers", p.value(0x0E2) == 3 * 44 && p.value(0x0E6) == 0x2000 + 3 * 44);
    check("and the rest of the list stays", p.value(0x100, 1) == 0x4200 && p.value(0x180) == 0x100);
    m68k_write16(p.c, V_RI + 8, 16);
    m68k_view_scroll(p.c, V_VP);
    check("sixteen points are a word and no delay", p.value(0x092) == 0x38 && p.value(0x102) == 0 &&
          p.value(0x0E2) == 3 * 44 + 2 && p.value(0x108) == 4);

    /* Further left than the chips can begin: what is cut there is not fetched. */
    m68k_write16(p.c, V_RI + 8, 0);
    m68k_write16(p.c, V_RI + 10, 0);
    m68k_write16(p.c, V_VP + 28, (UWORD)-80);
    p.merge();
    check("columns left of the display are cut", p.value(0x08E) == 0x2C51 && p.value(0x0E2) == 4 &&
          p.value(0x092) == 0x20 && p.value(0x102) == 0);
}

static void test_view_modes()
{
    ViewProgram p;

    p.port(V_VP, V_RI, 640, 200);
    p.raster(V_RI, V_BM, V_PLANES, 80, 200, 2);
    m68k_write16(p.c, V_VP + 32, 0x8000);
    p.merge();
    check("high resolution", p.value(0x092) == 0x3C && p.value(0x094) == 0xD4 && p.value(0x08E) == 0x2C81 &&
          p.value(0x090) == 0xF4C1 && p.value(0x108) == 0 && p.value(0x100, 1) == 0xA200);
    m68k_write16(p.c, V_RI + 8, 6);
    p.merge();
    check("scrolled", p.value(0x092) == 0x38 && p.value(0x094) == 0xD8 && p.value(0x102) == 0x55 &&
          (WORD)p.value(0x108) == -4 && p.value(0x0E2) == 0);
    m68k_write16(p.c, V_RI + 8, 0);

    p.port(V_VP, V_RI, 320, 200);
    p.raster(V_RI, V_BM, V_PLANES, 40, 200, 6);
    m68k_write16(p.c, V_VP + 32, 0x0800);
    p.merge();
    check("hold and modify", p.value(0x100, 1) == 0x6A00);
    m68k_write16(p.c, V_VP + 32, 0x0080);
    p.merge();
    check("six planes without it are half bright", p.value(0x100, 1) == 0x6200);

    p.raster(V_RI, V_BM, V_PLANES, 40, 200, 3);
    p.raster(V_RI2, V_BM2, V_BACK, 44, 200, 2);
    m68k_write32(p.c, V_RI, V_RI2);
    m68k_write16(p.c, V_RI2 + 8, 1);
    m68k_write16(p.c, V_VP + 32, 0x0440);
    p.merge();
    check("a dual playfield has its planes in turn", p.value(0x100, 1) == 0x5600 && p.value(0x104) == 0x64 &&
          p.value(0x0E0) == 3 && p.value(0x0E2) == 0xFFFE && p.value(0x0E4) == 6 && p.value(0x0E8) == 4 && p.value(0x0EA) == 0x1FFE &&
          p.value(0x0F0) == 4);
    check("a delay and a modulo for each, and one fetch", p.value(0x102) == 0xF0 && p.value(0x092) == 0x30 &&
          (WORD)p.value(0x108) == -2 && p.value(0x10A) == 2);

    m68k_write16(p.c, V_VP + 32, 0x2000);
    p.merge();
    check("a hidden ViewPort is not shown", p.value(0x100, 1) == -1);
}

static void test_view_lines()
{
    ViewProgram p;
    Words list;

    p.raster(V_RI, V_BM, V_PLANES, 40, 256, 1);
    p.port(V_VP, V_RI, 320, 256);
    p.merge();
    check("the end of a ViewPort past line 255 is behind a wait for that line",
          has_words(p.words(), {{0x100, 0x1200}, {0xFFDF, 0xFFFE}, {0x2C01, 0xFFFE}, {0x100, 0x0200}}) &&
          p.value(0x090) == 0x2CC1);

    /* The second, in the program's order the first, 2 lines below the other */
    p.port(V_VP, V_RI, 320, 100);
    p.port(V_VP2, V_RI, 320, 50);
    m68k_write32(p.c, V_VIEW, V_VP2);
    m68k_write32(p.c, V_VP2, V_VP);
    m68k_write16(p.c, V_VP2 + 30, 102);
    p.merge();
    list = p.words();
    check("two ViewPorts go from the top down",
          has_words(list, {{0x2C01, 0xFFFE}, {0x100, 0x1200}, {0x9001, 0xFFFE}, {0x100, 0x0200}}) &&
          has_words(list, {{0x9201, 0xFFFE}, {0x100, 0x1200}, {0xC401, 0xFFFE}, {0x100, 0x0200}, {0xFFFF, 0xFFFE}}) &&
          p.value(0x0E2, 1) == 0 && p.value(0x08E, 1) == 0x2C81 && p.value(0x090, 1) == p.value(0x090));
    m68k_write16(p.c, V_VP2 + 30, 100);
    p.merge();
    check("without a line between them the second loses its first row",
          has_words(p.words(), {{0x9101, 0xFFFE}, {0x100, 0x1200}}) && p.value(0x0E2, 1) == 40);
}

static void user_list(ViewProgram &p, ULONG ins, const std::vector<std::array<UWORD, 3>> &list)
{
    for (const auto &i : list)
        for (UWORD w : i)
        {
            m68k_write16(p.c, ins, w);
            ins += 2;
        }
}

static void test_view_user()
{
    ViewProgram p;

    m68k_write32(p.c, V_VP + 20, V_UCL);
    m68k_write32(p.c, V_UCL + 4, V_CL);
    m68k_write32(p.c, V_CL + 12, V_INS);
    m68k_write16(p.c, V_CL + 28, 4);
    m68k_write16(p.c, V_CL + 30, 4);
    m68k_write32(p.c, V_CL2 + 12, V_INS2);
    m68k_write16(p.c, V_CL2 + 28, 6);
    m68k_write16(p.c, V_CL2 + 30, 8);
    user_list(p, V_INS, {{1, 10, 0}, {0, 0x180, 0xF00}, {1, 20, 100}, {2, V_CL2 >> 16, V_CL2 & 0xFFFF}});
    user_list(p, V_INS2, {{0, 0x182, 0x0F0}, {1, 199, 0}, {0, 0x180, 0}, {1, 200, 0}, {0, 0x180, 0xFFF}, {1, 10000, 255}});
    p.merge();
    check("the waits of a user Copper list count from the ViewPort, and end with it",
          has_words(p.words(), {{0x2C01, 0xFFFE}, {0x100, 0x4200}, {0x3601, 0xFFFE}, {0x180, 0xF00}, {0x4073, 0xFFFE},
                                {0x182, 0x0F0}, {0xF301, 0xFFFE}, {0x180, 0}, {0xF401, 0xFFFE}, {0x100, 0x0200}}));

    /* A list that leads back to itself */
    m68k_write32(p.c, V_VIEW + 4, 0);
    user_list(p, V_INS, {{2, V_CL >> 16, V_CL & 0xFFFF}});
    m68k_write32(p.c, V_UCL, V_UCL);
    check("a ring ends", p.merge() == MCOP_OK && p.words().back().first == 0xFFFF);

    m68k_write32(p.c, V_UCL, 0);
    m68k_write16(p.c, V_VP + 30, 56);
    user_list(p, V_INS, {{1, 155, 0}, {1, 156, 0}, {1, 157, 0}, {1, 10000, 255}});
    p.merge();
    check("line 256 comes after the end of line 255",
          has_words(p.words(), {{0xFF01, 0xFFFE}, {0xFFDF, 0xFFFE}, {0x1FE, 0}, {0x0001, 0xFFFE}, {0x0101, 0xFFFE},
                                {0x2C01, 0xFFFE}, {0x100, 0x0200}}));
}

/* Count says how many instructions a list has, not MaxCount. */
static void test_view_user_count()
{
    ViewProgram p;

    m68k_write32(p.c, V_VP + 20, V_UCL);
    m68k_write32(p.c, V_UCL + 4, V_CL);
    m68k_write32(p.c, V_CL + 12, V_INS);
    m68k_write16(p.c, V_CL + 30, 4);
    user_list(p, V_INS, {{0, 0x1FC, 0x1234}, {0, 0x1FC, 0x1234}});
    p.merge();
    check("an empty user Copper list adds nothing", !has_words(p.words(), {{0x1FC, 0x1234}}));
    m68k_write32(p.c, V_VIEW + 4, 0);
    m68k_write16(p.c, V_CL + 28, 1);
    p.merge();
    check("and one with an instruction adds that one",
          has_words(p.words(), {{0x1FC, 0x1234}}) && !has_words(p.words(), {{0x1FC, 0x1234}, {0x1FC, 0x1234}}));
}

/* A ViewPort without a ColorMap, as one game has: its colours are in the
   lists only, and those set before MrgCop() are kept for it. */
static void test_view_colors()
{
    ViewProgram p;
    ULONG first;

    m68k_write32(p.c, V_VP + 4, 0);
    m68k_view_color(p.c, V_VP, 1, 0x123);
    m68k_view_color(p.c, V_VP, 32, 0x456);
    p.merge();
    check("its list has 32 colours", p.value(0x180) == 0 && p.value(0x182) == 0x123 && p.value(0x1BE) == 0);
    first = p.list();
    m68k_write32(p.c, V_VIEW + 4, 0);
    p.merge();
    m68k_view_color(p.c, V_VP, 31, 0x789);
    check("a later colour goes to every list of the ViewPort", p.value(0x1BE) == 0x789 &&
          has_words(p.words(first), {{0x1BE, 0x789}}));
    m68k_view_port_init(p.c, V_VP);
    p.merge();
    check("InitVPort() forgets them", p.value(0x182) == 0 && p.value(0x1BE) == 0);
}

/* The time of a line, for WaitTOF() and WaitBOVP(), from the beam */
static void test_view_time()
{
    ViewProgram p;

    fake.read_value = 0x8008;
    check("the beam's line", m68k_chips_beam(p.c) == 128);
    const UQUAD now = m68k_chips_now(p.c);
    const ULONG line = 3546895 / 15625;
    /* VPOSR and VHPOSR both read 0x8008 here: a long frame, line 128, clock 8 */
    check("a line that has passed is the next frame's", m68k_chips_line_at(p.c, 0) == now + (313 - 128) * line - 8 + 8);
    check("one below is this frame's", m68k_chips_line_at(p.c, 138) == now + 10 * line - 8 + 8);
    fake.read_value = 0x0008;
    check("a short frame has a line less", m68k_chips_line_at(p.c, 0) == now + 312 * line - 8 + 8);
    /* Line 2 * 256 + 128, clock 10 */
    fake.read_value = 0x800A;
    check("a line the chips cannot be at does not wait for ever", m68k_chips_line_at(p.c, 0) == now + line - 10 + 8);
    check("clocks in microseconds", m68k_chips_us(p.c, 3546895) == 1000001);
}

static void test_views()
{
    test_view_list();
    test_view_lists();
    test_view_scroll();
    test_view_modes();
    test_view_lines();
    test_view_user();
    test_view_user_count();
    test_view_colors();
    test_view_time();
}
