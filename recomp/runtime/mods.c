/* mods.c - file mods: each mod is a folder in user/mods/ that mirrors the disc's files (the "files" folder of an
 * extracted disc: Dolphin's Properties > Filesystem > Extract Entire Disc writes it). Any file in a mod replaces the
 * disc's file of that name, at any size (dvd.c gives it a place past the end of the disc and rewrites the disc's
 * file table to point there). A mod may also keep its files under a files/ folder of its own.
 *
 * Which mods are on, and their order, is kept in user/mods.cfg ("on <folder>" / "off <folder>" lines, in order);
 * the start screen's Mods page sets them. A mod found there for the first time is on, at the end of the list. When
 * two mods change the same file, the one further down the list wins. The game's code can't be changed this way
 * (it's recompiled into the program): .dol and .rel files in a mod are left out. SFA_NO_MODS=1 turns every mod off
 * for a run. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#define mkdir_one(p) _mkdir(p)
#else
#include <dirent.h>
#include <strings.h>
#include <unistd.h>
#define mkdir_one(p) mkdir((p), 0755)
#endif
#include "runtime.h"

#define MODS_DIR "user/mods"
#define MODS_CFG "user/mods.cfg"
#define MAX_MODS 64

typedef struct { char name[128]; int on, nfiles; } Mod;
static Mod g_mods[MAX_MODS];
static int g_nmods;

static int is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR;
}
static int is_file(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && (st.st_mode & S_IFMT) == S_IFREG;
}

/* calls fn(name, is_directory) for each entry of dir but . and .. (and hidden ones) */
static void each_entry(const char *dir, void (*fn)(const char *dir, const char *name, int is_dir, void *u), void *u) {
#ifdef _WIN32
    char pattern[1200];
    snprintf(pattern, sizeof pattern, "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.cFileName[0] == '.' || (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN)) continue;
        fn(dir, fd.cFileName, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0, u);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    char full[1200];
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        snprintf(full, sizeof full, "%s/%s", dir, de->d_name);
        fn(dir, de->d_name, is_dir(full), u);
    }
    closedir(d);
#endif
}

static int find_mod(const char *name) {
    for (int i = 0; i < g_nmods; i++) if (!strcmp(g_mods[i].name, name)) return i;
    return -1;
}
static void add_mod(const char *name, int on) {
    if (g_nmods >= MAX_MODS || find_mod(name) >= 0 || strlen(name) >= sizeof g_mods[0].name) return;
    snprintf(g_mods[g_nmods].name, sizeof g_mods[0].name, "%s", name);
    g_mods[g_nmods].on = on;
    g_mods[g_nmods].nfiles = 0;
    g_nmods++;
}

static void count_files(const char *dir, const char *name, int dir_flag, void *u) {
    char full[1200];
    snprintf(full, sizeof full, "%s/%s", dir, name);
    if (dir_flag) each_entry(full, count_files, u);
    else ++*(int *)u;
}

/* new folders (not in mods.cfg yet), to sort before they're added */
static char g_new[MAX_MODS][128];
static int g_nnew;
static void note_folder(const char *dir, const char *name, int dir_flag, void *u) {
    (void)dir; (void)u;
    if (dir_flag && g_nnew < MAX_MODS && strlen(name) < sizeof g_new[0] && find_mod(name) < 0)
        snprintf(g_new[g_nnew++], sizeof g_new[0], "%s", name);
}
static int cmp_names(const void *a, const void *b) {
#ifdef _WIN32
    return _stricmp((const char *)a, (const char *)b);
#else
    return strcasecmp((const char *)a, (const char *)b);
#endif
}

void mods_scan(void) {
    g_nmods = 0;
    if (!is_dir(MODS_DIR)) { mkdir_one("user"); mkdir_one(MODS_DIR); } /* so there's a place to put them */
    FILE *f = fopen(MODS_CFG, "r");
    if (f) {
        char line[300];
        while (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            int on = !strncmp(line, "on ", 3);
            if (!on && strncmp(line, "off ", 4)) continue;
            const char *name = line + (on ? 3 : 4);
            char path[400];
            snprintf(path, sizeof path, "%s/%s", MODS_DIR, name);
            if (is_dir(path)) add_mod(name, on);
        }
        fclose(f);
    }
    g_nnew = 0;
    each_entry(MODS_DIR, note_folder, NULL);
    qsort(g_new, (size_t)g_nnew, sizeof g_new[0], cmp_names);
    for (int i = 0; i < g_nnew; i++) add_mod(g_new[i], 1);
    for (int i = 0; i < g_nmods; i++) {
        char path[400];
        snprintf(path, sizeof path, "%s/%s", MODS_DIR, g_mods[i].name);
        each_entry(path, count_files, &g_mods[i].nfiles);
    }
}

void mods_save(void) {
    FILE *f = fopen(MODS_CFG, "w");
    if (!f) return;
    fprintf(f, "# Mods in user/mods/, in order (a mod further down wins when two change the same file).\n");
    for (int i = 0; i < g_nmods; i++) fprintf(f, "%s %s\n", g_mods[i].on ? "on" : "off", g_mods[i].name);
    fclose(f);
}

int mods_count(void) { return g_nmods; }
const char *mods_name(int i) { return i >= 0 && i < g_nmods ? g_mods[i].name : ""; }
int mods_on(int i) { return i >= 0 && i < g_nmods && g_mods[i].on; }
int mods_files(int i) { return i >= 0 && i < g_nmods ? g_mods[i].nfiles : 0; }
void mods_set(int i, int on) { if (i >= 0 && i < g_nmods) g_mods[i].on = on; }
/* moves mod i one place up (-1) or down (+1); returns where it is now */
int mods_move(int i, int dir) {
    int j = i + dir;
    if (i < 0 || i >= g_nmods || j < 0 || j >= g_nmods) return i;
    Mod t = g_mods[i];
    g_mods[i] = g_mods[j];
    g_mods[j] = t;
    return j;
}
int mods_any_on(void) {
    if (getenv("SFA_NO_MODS") && atoi(getenv("SFA_NO_MODS"))) return 0;
    for (int i = 0; i < g_nmods; i++) if (g_mods[i].on) return 1;
    return 0;
}

/* The file of a mod that stands for the disc file at rel (a path under the disc's files/ folder, e.g.
 * "bgm/A00001.dsp"): <mod>/files/<rel> or <mod>/<rel>. Returns 1 and the path if there is one. */
int mods_file_for(int i, const char *rel, char *out, size_t n) {
    if (i < 0 || i >= g_nmods || !g_mods[i].on) return 0;
    snprintf(out, n, "%s/%s/files/%s", MODS_DIR, g_mods[i].name, rel);
    if (is_file(out)) return 1;
    snprintf(out, n, "%s/%s/%s", MODS_DIR, g_mods[i].name, rel);
    return is_file(out);
}

/* the mods folder's full path, to show */
void mods_folder(char *out, size_t n) {
#ifdef _WIN32
    if (!GetFullPathNameA(MODS_DIR, (DWORD)n, out, NULL)) snprintf(out, n, "%s", MODS_DIR);
#else
    if (!realpath(MODS_DIR, out)) snprintf(out, n, "%s", MODS_DIR);
#endif
}

/* opens the mods folder in the system's file manager (not in the Deck's Game Mode) */
void mods_open_folder(void) {
    char p[1100];
    mods_folder(p, sizeof p);
#ifdef _WIN32
    ShellExecuteA(NULL, "open", p, NULL, NULL, SW_SHOWNORMAL);
#else
    char cmd[1300];
    snprintf(cmd, sizeof cmd, "xdg-open '%s' >/dev/null 2>&1 &", p);
    if (system(cmd)) { /* nothing to do */ }
#endif
}
