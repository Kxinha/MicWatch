/* Renders one icon with src/draw.h and writes the 44 px ARGB32 pixels to
 * stdout, for tests/t_render.py which compares them with QPainter.
 *   render_dump STYLE COLOR LEVEL ANIM PHASE SIZE MUTED */
#define MW_LIBC
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/draw.h"

static int find(const char *const *list, const char *name)
{
    for (int i = 0; list[i]; i++)
        if (!strcmp(list[i], name)) return i;
    return -1;
}

int main(int argc, char **argv)
{
    if (argc < 8) return 2;
    int style = find(STYLES, argv[1]), an = find(ANIMS, argv[4]);
    struct col c = parse_color(argv[2]);
    double level = atof(argv[3]), phase = atof(argv[5]), size = atof(argv[6]);
    struct anim st = an <= 0 ? anim_plain(1) : anim_state(an, phase, level);
    if (an < 0) st.alpha = atof(argv[4] + 1); /* "a0.85" = plain with that alpha */
    static unsigned char big[CV * CV * 4], small[CV * CV];
    render_icon(style, c, level, &st, size, atoi(argv[7]));
    export_pixmaps(big, small);
    fwrite(big, 1, sizeof big, stdout);
    fwrite(small, 1, (CV / 2) * (CV / 2) * 4, stdout);
    return 0;
}
