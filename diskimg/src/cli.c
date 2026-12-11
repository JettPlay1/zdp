/* командная строка */
#include "ops.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { O_PART, O_VERBOSE, O_LONG, O_REC, O_OUT, O_DEST, O_PARENTS, O_FS, O_SIZE, O_CONT, O_LABEL, O_FROM, O_HELP };

typedef struct { const char *lname; char sname; int arg; int id; } optdef;

typedef struct {
    int part;
    const char *out, *dest, *fs, *size, *cont, *label, *from;
    int longf, rec, parents;
} opts_t;

static const char *g_cmd = "";

static void usage_err(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
#include <stdarg.h>
static void usage_err(const char *fmt, ...) {
    fprintf(stderr, "usage: diskimg [-p N] [-v] {info,ls,cat,extract,add,rm,mkdir,create} ...\n");
    fprintf(stderr, "diskimg: ");
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    exit(2);
}

static void apply(opts_t *o, int id, const char *val) {
    switch (id) {
    case O_PART: {
        char *end;
        long v = strtol(val, &end, 10);
        if (!*val || *end || v < 0 || v > 1000000) usage_err("argument -p/--part: invalid int value: '%s'", val);
        o->part = (int)v;
        break;
    }
    case O_VERBOSE: dimg_verbose = 1; break;
    case O_LONG: o->longf = 1; break;
    case O_REC: o->rec = 1; break;
    case O_OUT: o->out = val; break;
    case O_DEST: o->dest = val; break;
    case O_PARENTS: o->parents = 1; break;
    case O_FS: o->fs = val; break;
    case O_SIZE: o->size = val; break;
    case O_CONT: o->cont = val; break;
    case O_LABEL: o->label = val; break;
    case O_FROM: o->from = val; break;
    case O_HELP: {
        static const char *const help[][2] = {
            {"info",    "usage: diskimg info IMAGE [-p N]\n"
                        "  show container, partition table and file system\n"
                        "  -p N   partition number (default: first supported)\n"},
            {"ls",      "usage: diskimg ls IMAGE [PATH] [-l] [-r] [-p N]\n"
                        "  list a directory (default /)\n"
                        "  -l     long format: date, size\n"
                        "  -r     recursive\n"
                        "  -p N   partition number\n"},
            {"cat",     "usage: diskimg cat IMAGE PATH [-p N]\n"
                        "  write a file from the image to stdout\n"
                        "  -p N   partition number\n"},
            {"extract", "usage: diskimg extract IMAGE [PATH...] -o DIR [-p N]\n"
                        "  copy files/directories from the image (default /) into DIR\n"
                        "  -o DIR output directory\n"
                        "  -p N   partition number\n"},
            {"add",     "usage: diskimg add IMAGE SRC... [-d DEST] [-p N]\n"
                        "  copy local files/directories into the image, replacing existing files\n"
                        "  -d DEST destination directory in the image (default /)\n"
                        "  -p N   partition number\n"},
            {"rm",      "usage: diskimg rm IMAGE PATH... [-r] [-p N]\n"
                        "  delete files from the image\n"
                        "  -r     delete directories recursively\n"
                        "  -p N   partition number\n"},
            {"mkdir",   "usage: diskimg mkdir IMAGE PATH [-p] [--part N]\n"
                        "  create a directory in the image\n"
                        "  -p       create parent directories as needed\n"
                        "  --part N partition number\n"},
            {"create",  "usage: diskimg create IMAGE --fs FS [--size SIZE] [--container C] [--label L] [--from DIR]\n"
                        "  create a new image\n"
                        "  --fs FS         fat12, fat16, fat32, ntfs, iso9660\n"
                        "  --size SIZE     360K, 720K, 1.2M, 1.44M, 2.88M (floppy) or e.g. 64M, 2G\n"
                        "  --container C   raw (default), vhd-fixed, vhd-dynamic\n"
                        "  --label L       volume label\n"
                        "  --from DIR      fill the image with the contents of DIR\n"},
        };
        for (size_t k = 0; k < sizeof help / sizeof help[0]; k++)
            if (strcmp(g_cmd, help[k][0]) == 0) {
                fputs(help[k][1], stdout);
                fputs("  -v     verbose\n  -h     this help\n", stdout);
                exit(0);
            }
        printf("usage: diskimg [-p N] [-v] {info,ls,cat,extract,add,rm,mkdir,create} ...\n"
               "  run 'diskimg COMMAND -h' for help on a command\n");
        exit(0);
    }
    }
}

/* Разбирает argv */
static int parse(int argc, char **argv, int i, const optdef *defs, int ndefs, opts_t *o, char **pos, int stop_at_pos) {
    int np = 0, only_pos = 0;
    for (; i < argc; i++) {
        char *a = argv[i];
        if (only_pos || a[0] != '-' || !a[1]) {
            if (stop_at_pos) return i;
            pos[np++] = a;
            continue;
        }
        if (!strcmp(a, "--")) { only_pos = 1; continue; }
        if (a[1] == '-') {
            char *eq = strchr(a, '=');
            size_t nl = eq ? (size_t)(eq - a) - 2 : strlen(a) - 2;
            const optdef *hit = NULL;
            int cnt = 0;
            for (int k = 0; k < ndefs; k++) {
                if (!defs[k].lname) continue;
                if (!strncmp(defs[k].lname, a + 2, nl)) {
                    if (strlen(defs[k].lname) == nl) { hit = &defs[k]; cnt = 1; break; }
                    hit = &defs[k];
                    cnt++;
                }
            }
            if (cnt == 0) usage_err("unrecognized arguments: %s", a);
            if (cnt > 1) usage_err("ambiguous option: %s", a);
            if (hit->arg) {
                const char *v = eq ? eq + 1 : (i + 1 < argc ? argv[++i] : NULL);
                if (!v) usage_err("argument --%s: expected one argument", hit->lname);
                apply(o, hit->id, v);
            } else {
                if (eq) usage_err("argument --%s: ignored explicit argument '%s'", hit->lname, eq + 1);
                apply(o, hit->id, NULL);
            }
            continue;
        }
        for (char *c = a + 1; *c; c++) {
            const optdef *hit = NULL;
            for (int k = 0; k < ndefs; k++)
                if (defs[k].sname == *c) hit = &defs[k];
            if (!hit) usage_err("unrecognized arguments: %s", a);
            if (hit->arg) {
                const char *v = c[1] ? c + 1 : (i + 1 < argc ? argv[++i] : NULL);
                if (!v) usage_err("argument -%c: expected one argument", *c);
                apply(o, hit->id, v);
                break;
            }
            apply(o, hit->id, NULL);
        }
    }
    return np;
}

static void arity(int np, int min, int max) {
    if (np < min) usage_err("the following arguments are required for %s", g_cmd);
    if (max >= 0 && np > max) usage_err("unrecognized arguments: (too many arguments for %s)", g_cmd);
}

static int report(dimg_err e) {
    if (e == DIMG_OK) return 0;
    fflush(stdout);
    const char *m = dimg_errmsg();
    fprintf(stderr, "diskimg: %s\n", strcmp(m, "unknown error") ? m : dimg_strerror(e));
    return 1;
}

int main(int argc, char **argv) {
    static const optdef gdefs[] = {{"part", 'p', 1, O_PART}, {"verbose", 'v', 0, O_VERBOSE}, {"help", 'h', 0, O_HELP}};
    opts_t o = {.part = -1};
    char *pos[argc + 1];
    memset(pos, 0, sizeof pos);
    int ci = parse(argc, argv, 1, gdefs, 3, &o, pos, 1);
    if (ci >= argc) usage_err("the following arguments are required: cmd");
    const char *cmd = g_cmd = argv[ci];
    const optdef common[] = {{"part", 'p', 1, O_PART}, {"verbose", 'v', 0, O_VERBOSE}, {"help", 'h', 0, O_HELP}};
    const optdef mk[] = {{"part", 0, 1, O_PART}, {"verbose", 'v', 0, O_VERBOSE}, {"help", 'h', 0, O_HELP},
                         {"parents", 'p', 0, O_PARENTS}};
    const optdef ls[] = {{"part", 'p', 1, O_PART}, {"verbose", 'v', 0, O_VERBOSE}, {"help", 'h', 0, O_HELP},
                         {"long", 'l', 0, O_LONG}, {"recursive", 'r', 0, O_REC}};
    const optdef ex[] = {{"part", 'p', 1, O_PART}, {"verbose", 'v', 0, O_VERBOSE}, {"help", 'h', 0, O_HELP},
                         {"output", 'o', 1, O_OUT}};
    const optdef ad[] = {{"part", 'p', 1, O_PART}, {"verbose", 'v', 0, O_VERBOSE}, {"help", 'h', 0, O_HELP},
                         {"dest", 'd', 1, O_DEST}};
    const optdef rm[] = {{"part", 'p', 1, O_PART}, {"verbose", 'v', 0, O_VERBOSE}, {"help", 'h', 0, O_HELP},
                         {"recursive", 'r', 0, O_REC}};
    const optdef cr[] = {{"verbose", 'v', 0, O_VERBOSE}, {"help", 'h', 0, O_HELP}, {"fs", 0, 1, O_FS},
                         {"size", 0, 1, O_SIZE}, {"container", 0, 1, O_CONT}, {"label", 0, 1, O_LABEL},
                         {"from", 0, 1, O_FROM}};
    int np;
#define PARSE(d) parse(argc, argv, ci + 1, d, (int)(sizeof d / sizeof *d), &o, pos, 0)
    if (!strcmp(cmd, "info")) {
        np = PARSE(common); arity(np, 1, 1);
        return report(op_info(pos[0], o.part));
    } else if (!strcmp(cmd, "ls")) {
        np = PARSE(ls); arity(np, 1, 2);
        return report(op_ls(pos[0], o.part, np > 1 ? pos[1] : "/", o.longf, o.rec));
    } else if (!strcmp(cmd, "cat")) {
        np = PARSE(common); arity(np, 2, 2);
        return report(op_cat(pos[0], o.part, pos[1]));
    } else if (!strcmp(cmd, "extract")) {
        np = PARSE(ex); arity(np, 1, -1);
        if (!o.out) usage_err("the following arguments are required: -o/--output");
        return report(op_extract(pos[0], o.part, pos + 1, np - 1, o.out));
    } else if (!strcmp(cmd, "add")) {
        np = PARSE(ad); arity(np, 2, -1);
        return report(op_add(pos[0], o.part, pos + 1, np - 1, o.dest ? o.dest : "/"));
    } else if (!strcmp(cmd, "rm")) {
        np = PARSE(rm); arity(np, 2, -1);
        return report(op_rm(pos[0], o.part, pos + 1, np - 1, o.rec));
    } else if (!strcmp(cmd, "mkdir")) {
        np = PARSE(mk); arity(np, 2, 2);
        return report(op_mkdir(pos[0], o.part, pos[1], o.parents));
    } else if (!strcmp(cmd, "create")) {
        np = PARSE(cr); arity(np, 1, 1);
        if (!o.fs) usage_err("the following arguments are required: --fs");
        const char *fsok[] = {"fat12", "fat16", "fat32", "ntfs", "iso9660"};
        int ok = 0;
        for (size_t i = 0; i < 5; i++) ok |= !strcmp(o.fs, fsok[i]);
        if (!ok) usage_err("argument --fs: invalid choice: '%s' (choose from 'fat12', 'fat16', 'fat32', 'ntfs', 'iso9660')", o.fs);
        if (o.cont && strcmp(o.cont, "raw") && strcmp(o.cont, "vhd-fixed") && strcmp(o.cont, "vhd-dynamic"))
            usage_err("argument --container: invalid choice: '%s' (choose from 'raw', 'vhd-fixed', 'vhd-dynamic')", o.cont);
        create_opts co = {o.fs, o.size, o.cont, o.label, o.from};
        int usage = 0;
        dimg_err e = op_create(pos[0], &co, &usage);
        int rc = report(e);
        return (e && usage) ? 2 : rc;
    }
    usage_err("argument cmd: invalid choice: '%s' (choose from 'info', 'ls', 'cat', 'extract', 'add', 'rm', 'mkdir', 'create')", cmd);
}
