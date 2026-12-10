/*
 * gtree - filter `tree` / `tree /F` output through .gitignore
 *
 * Usage:
 *   gtree                                           (auto-runs tree)
 *   tree /F | gtree                                 (Windows)
 *   tree | gtree                                    (Linux/macOS)
 *   gtree -f | zip -@ project.zip                   (pipe files to zip)
 *   gtree -f | tar -czf project.tar.gz -T -         (pipe files to tar)
 *   gtree -0 | tar --null -a -cf project.zip -T -   (NUL-safe zip via tar)
 *
 * See README.md for full documentation, build, and installation
 * instructions for Windows, macOS, and Linux.
 */

#ifndef _WIN32
  #define _POSIX_C_SOURCE 200809L
#endif

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
  #define WIN32_LEAN_AND_MEAN
  #include <windows.h>
  #include <fcntl.h>
  #include <io.h>
  #define gtree_isatty  _isatty
  #define gtree_fileno  _fileno
  #define gtree_popen   _popen
  #define gtree_pclose  _pclose
  #define GTREE_TREE_CMD "tree /F /A"
#else
  #include <unistd.h>
  #define gtree_isatty  isatty
  #define gtree_fileno  fileno
  #define gtree_popen   popen
  #define gtree_pclose  pclose
  #define GTREE_TREE_CMD "tree"
#endif

#include "gitignore.h"
#include "treeio.h"

#define GTREE_VERSION "1.2.0"

#define ANSI_RESET  "\x1b[0m"
#define ANSI_BOLD   "\x1b[1m"
#define ANSI_DIM    "\x1b[2m"
#define ANSI_RED    "\x1b[1;31m"
#define ANSI_YELLOW "\x1b[1;33m"
#define ANSI_CYAN   "\x1b[1;36m"

typedef enum {
    COLOR_AUTO = 0,
    COLOR_ALWAYS,
    COLOR_NEVER
} ColorMode;

/* ------------------------------------------------------------------ */
/* Terminal / color helpers (following https://clig.dev & no-color.org) */
/* ------------------------------------------------------------------ */

#ifdef _WIN32
static int enable_win_vt(DWORD std_handle) {
    HANDLE h = GetStdHandle(std_handle);
    DWORD mode = 0;
    if (h == INVALID_HANDLE_VALUE || h == NULL) return 0;
    if (!GetConsoleMode(h, &mode)) return 0;
    if (mode & 0x0004 /* ENABLE_VIRTUAL_TERMINAL_PROCESSING */) return 1;
    return SetConsoleMode(h, mode | 0x0004) != 0;
}
#endif

static int should_use_color(FILE *stream, ColorMode mode, int is_stderr) {
    const char *no_color;
    const char *force_color;
    const char *term;

    if (mode == COLOR_NEVER) return 0;
    if (mode == COLOR_ALWAYS) {
#ifdef _WIN32
        if (gtree_isatty(gtree_fileno(stream))) {
            enable_win_vt(is_stderr ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
        }
#else
        (void)is_stderr;
#endif
        return 1;
    }

    no_color = getenv("NO_COLOR");
    if (no_color && no_color[0] != '\0') return 0;

    force_color = getenv("CLICOLOR_FORCE");
    if (force_color && force_color[0] != '\0' && strcmp(force_color, "0") != 0) {
#ifdef _WIN32
        if (gtree_isatty(gtree_fileno(stream))) {
            enable_win_vt(is_stderr ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
        }
#endif
        return 1;
    }

    term = getenv("TERM");
    if (term && strcmp(term, "dumb") == 0) return 0;

    if (!gtree_isatty(gtree_fileno(stream))) return 0;

#ifdef _WIN32
    return enable_win_vt(is_stderr ? STD_ERROR_HANDLE : STD_OUTPUT_HANDLE);
#else
    return 1;
#endif
}

/* ------------------------------------------------------------------ */
/* Diagnostics (always on stderr, with optional ANSI styling)         */
/* ------------------------------------------------------------------ */

static void diag_error(int use_color, const char *fmt, ...) {
    va_list ap;
    if (use_color) {
        fprintf(stderr, ANSI_RED "error:" ANSI_RESET " ");
    } else {
        fprintf(stderr, "gtree: error: ");
    }
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void diag_warn(int use_color, const char *fmt, ...) {
    va_list ap;
    if (use_color) {
        fprintf(stderr, ANSI_YELLOW "warning:" ANSI_RESET " ");
    } else {
        fprintf(stderr, "gtree: warning: ");
    }
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void diag_hint(int use_color, const char *fmt, ...) {
    va_list ap;
    if (use_color) {
        fprintf(stderr, ANSI_DIM "hint: ");
    } else {
        fprintf(stderr, "gtree: hint: ");
    }
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    if (use_color) {
        fprintf(stderr, ANSI_RESET "\n");
    } else {
        fputc('\n', stderr);
    }
}

/* ------------------------------------------------------------------ */
/* Path & argument helpers                                            */
/* ------------------------------------------------------------------ */

/* Returns a malloc'd copy of the current working directory's folder name
 * (e.g. "gtree" for "C:\Users\Admin\Downloads\temp\gtree"), or NULL on
 * failure. Preserves root paths like "C:\" or "/". */
static char *cwd_basename(void) {
    char *cwd = NULL;
    size_t len;
    const char *base;
    char *out;

#ifdef _WIN32
    DWORD needed = GetCurrentDirectoryA(0, NULL);
    if (needed == 0) return NULL;
    cwd = (char *)malloc((size_t)needed);
    if (!cwd) return NULL;
    if (GetCurrentDirectoryA(needed, cwd) == 0) {
        free(cwd);
        return NULL;
    }
#else
    size_t cap = 256;
    for (;;) {
        char *buf = (char *)malloc(cap);
        if (!buf) return NULL;
        if (getcwd(buf, cap) != NULL) {
            cwd = buf;
            break;
        }
        free(buf);
        if (cap >= 65536) return NULL;
        cap *= 2;
    }
#endif

    len = strlen(cwd);
    /* Trim trailing slashes unless we're at "/" or "X:\" */
    while (len > 1 && (cwd[len - 1] == '/' || cwd[len - 1] == '\\')) {
        if (len == 3 && cwd[1] == ':') break;
        cwd[--len] = '\0';
    }

    if (len == 1 && (cwd[0] == '/' || cwd[0] == '\\')) {
        base = cwd;
    } else if (len == 3 && cwd[1] == ':' && (cwd[2] == '\\' || cwd[2] == '/')) {
        base = cwd;
    } else {
        const char *slash = strrchr(cwd, '/');
        const char *bslash = strrchr(cwd, '\\');
        const char *last = slash;
        if (bslash && (!last || bslash > last)) last = bslash;
        base = last ? (last + 1) : cwd;
    }

    out = (char *)malloc(strlen(base) + 1);
    if (out) strcpy(out, base);
    free(cwd);
    return out;
}

/* True if `name` is a generic current-directory placeholder like "." or "C:." */
static int is_generic_cwd_root(const char *name) {
    if (!name) return 0;
    if (strcmp(name, ".") == 0) return 1;
    if (isalpha((unsigned char)name[0]) && name[1] == ':' &&
        name[2] == '.' && name[3] == '\0') {
        return 1;
    }
    return 0;
}

/* Returns the directory part of `path` (handling both '/' and '\\'
 * separators), or "." if `path` has no directory component. Always
 * malloc's a fresh string the caller must free. */
static char *dirname_of_path(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *bslash = strrchr(path, '\\');
    const char *last = slash;
    size_t len;
    char *out;

    if (bslash && (!last || bslash > last)) last = bslash;
    if (!last) {
        out = (char *)malloc(2);
        if (out) { out[0] = '.'; out[1] = '\0'; }
        return out;
    }

    len = (size_t)(last - path);
    if (len == 0) len = 1; /* "/foo" -> "/" */
    out = (char *)malloc(len + 1);
    if (!out) return NULL;
    memcpy(out, path, len);
    out[len] = '\0';
    return out;
}

/* Matches `-s VALUE`, `--long VALUE`, or `--long=VALUE`.
 * Returns 1 if the option matched (setting *out_val, or *missing_val=1 if
 * no value followed); returns 0 if argv[*idx] is not this option. */
static int match_opt_val(int argc, char **argv, int *idx,
                         const char *short_opt, const char *long_opt,
                         const char **out_val, int *missing_val) {
    const char *arg = argv[*idx];
    size_t long_len = long_opt ? strlen(long_opt) : 0;

    if ((short_opt && strcmp(arg, short_opt) == 0) ||
        (long_opt && strcmp(arg, long_opt) == 0)) {
        if (*idx + 1 < argc) {
            *out_val = argv[++(*idx)];
        } else {
            *missing_val = 1;
        }
        return 1;
    }

    if (long_opt && strncmp(arg, long_opt, long_len) == 0 && arg[long_len] == '=') {
        *out_val = arg + long_len + 1;
        return 1;
    }

    return 0;
}

/* ------------------------------------------------------------------ */
/* Help text (clig.dev: scannable, example-first, grouped options)    */
/* ------------------------------------------------------------------ */

static void print_heading(FILE *out, int use_color, const char *title) {
    if (use_color) {
        fprintf(out, ANSI_BOLD "%s" ANSI_RESET "\n", title);
    } else {
        fprintf(out, "%s\n", title);
    }
}

static void print_usage(FILE *out, int use_color) {
    if (use_color) {
        fprintf(out, ANSI_CYAN "gtree" ANSI_RESET " %s - filter `tree` output through .gitignore\n\n",
                GTREE_VERSION);
    } else {
        fprintf(out, "gtree %s - filter `tree` output through .gitignore\n\n",
                GTREE_VERSION);
    }

    print_heading(out, use_color, "USAGE");
    fprintf(out, "  gtree [options]\n");
    fprintf(out, "  tree /F | gtree [options]        (Windows)\n");
    fprintf(out, "  tree | gtree [options]           (Linux / macOS)\n\n");

    print_heading(out, use_color, "EXAMPLES");
    fprintf(out, "  Show the filtered project tree (runs `%s` automatically if nothing is piped):\n",
            GTREE_TREE_CMD);
    fprintf(out, "    gtree\n\n");
    fprintf(out, "  Pipe filtered files to popular compression tools (excludes .git & ignored files):\n");
    fprintf(out, "    gtree -f | zip -@ project.zip                         # Info-ZIP\n");
    fprintf(out, "    gtree -f | tar -czf project.tar.gz -T -               # tar.gz (Linux/macOS/Win)\n");
    fprintf(out, "    gtree -f | tar -a -cf project.zip -T -                # .zip via built-in tar (Win/BSD)\n");
    fprintf(out, "    gtree -0 | tar --null -czf project.tar.gz -T -        # NUL-safe for spaces/special names\n");
    fprintf(out, "    gtree -0 | xargs -0 7z a project.7z                   # 7-Zip (via xargs)\n");
    fprintf(out, "    gtree -f -o files.txt && 7z a project.7z @files.txt   # 7-Zip (listfile, any shell)\n\n");
    fprintf(out, "  Filter a saved tree listing from another machine:\n");
    fprintf(out, "    gtree -i listing.txt -g path/to/.gitignore -r path/to/project\n\n");

    print_heading(out, use_color, "OUTPUT OPTIONS");
    fprintf(out, "  -f, --files            Print relative file paths only (one per line, no tree art)\n");
    fprintf(out, "  -0, --null             Terminate paths with NUL instead of newline (implies -f)\n");
    fprintf(out, "  -o, --output FILE      Write output to FILE, or '-' for stdout (default: stdout)\n");
    fprintf(out, "      --color WHEN       Colorize tree/diagnostics: auto, always, never (default: auto)\n");
    fprintf(out, "      --no-color         Disable color (same as --color=never)\n\n");

    print_heading(out, use_color, "INPUT & FILTER OPTIONS");
    fprintf(out, "  -i, --input FILE       Read tree text from FILE, or '-' for stdin (default: stdin)\n");
    fprintf(out, "  -g, --gitignore FILE   Root .gitignore file (default: $GTREE_GITIGNORE or ./.gitignore)\n");
    fprintf(out, "  -r, --root DIR         Project directory for nested .gitignore files and .git/info/exclude\n");
    fprintf(out, "                         (default: directory of -g, or '.')\n\n");

    print_heading(out, use_color, "GENERAL OPTIONS");
    fprintf(out, "  -q, --quiet            Suppress non-error notices and warnings on stderr\n");
    fprintf(out, "  -v, --verbose          Print loaded rules and parser diagnostics to stderr\n");
    fprintf(out, "  -h, --help             Show this help and exit (also: `gtree help`)\n");
    fprintf(out, "  -V, --version          Show version and exit\n\n");

    print_heading(out, use_color, "ENVIRONMENT");
    fprintf(out, "  GTREE_GITIGNORE        Fallback path for --gitignore when -g is not given\n");
    fprintf(out, "  NO_COLOR               Disable color when set to any non-empty value\n");
    fprintf(out, "  CLICOLOR_FORCE         Force color when set to a non-empty value other than '0'\n\n");

    print_heading(out, use_color, "EXIT CODES");
    fprintf(out, "  0  Success\n");
    fprintf(out, "  1  Runtime error (I/O failure, unreadable -g file, or unparseable input)\n");
    fprintf(out, "  2  Invalid command-line arguments\n");
}

int main(int argc, char **argv) {
    const char *input_path = NULL;
    const char *gitignore_path = NULL;
    const char *output_path = NULL;
    const char *root_dir_arg = NULL;
    const char *gitignore_source = NULL;
    char *inferred_root_dir = NULL;

    int verbose = 0;
    int quiet = 0;
    int files_only = 0;
    int nul_delim = 0;
    int force_stdin = 0;
    int show_help = 0;
    int show_version = 0;
    ColorMode color_mode = COLOR_AUTO;

    int use_color_err;
    int use_color_out;
    int i;
    int end_of_opts = 0;

    FILE *in = stdin;
    FILE *out = stdout;
    TreeStyle style = STYLE_WIN_ASCII;
    TreeNode *root;
    IgnoreList *root_ignores;
    IgnoreChain *chain;
    int dirs = 0, files = 0;

    /* Pre-scan color flags so usage errors respect --no-color / --color */
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) break;
        if (strcmp(argv[i], "--no-color") == 0 || strcmp(argv[i], "--color=never") == 0) {
            color_mode = COLOR_NEVER;
        } else if (strcmp(argv[i], "--color=always") == 0) {
            color_mode = COLOR_ALWAYS;
        } else if (strcmp(argv[i], "--color=auto") == 0) {
            color_mode = COLOR_AUTO;
        } else if (strcmp(argv[i], "--color") == 0 && i + 1 < argc) {
            if (strcmp(argv[i + 1], "never") == 0) color_mode = COLOR_NEVER;
            else if (strcmp(argv[i + 1], "always") == 0) color_mode = COLOR_ALWAYS;
            else if (strcmp(argv[i + 1], "auto") == 0) color_mode = COLOR_AUTO;
            i++;
        }
    }
    use_color_err = should_use_color(stderr, color_mode, 1);

    /* Support `gtree help` as recommended by clig.dev */
    if (argc == 2 && strcmp(argv[1], "help") == 0) {
        print_usage(stdout, should_use_color(stdout, color_mode, 0));
        return 0;
    }

    for (i = 1; i < argc; i++) {
        const char *arg = argv[i];
        const char *val = NULL;
        int missing = 0;

        if (!end_of_opts && strcmp(arg, "--") == 0) {
            end_of_opts = 1;
            continue;
        }

        if (!end_of_opts) {
            if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
                show_help = 1;
                continue;
            }
            if (strcmp(arg, "-V") == 0 || strcmp(arg, "--version") == 0) {
                show_version = 1;
                continue;
            }
            if (strcmp(arg, "-v") == 0 || strcmp(arg, "--verbose") == 0) {
                verbose = 1;
                continue;
            }
            if (strcmp(arg, "-q") == 0 || strcmp(arg, "--quiet") == 0) {
                quiet = 1;
                continue;
            }
            if (strcmp(arg, "-f") == 0 || strcmp(arg, "--files") == 0) {
                files_only = 1;
                continue;
            }
            if (strcmp(arg, "-0") == 0 || strcmp(arg, "--null") == 0) {
                files_only = 1;
                nul_delim = 1;
                continue;
            }
            if (strcmp(arg, "--no-color") == 0) {
                color_mode = COLOR_NEVER;
                continue;
            }
            if (match_opt_val(argc, argv, &i, NULL, "--color", &val, &missing)) {
                if (missing) {
                    diag_error(use_color_err, "option '--color' requires a value (auto, always, or never)");
                    diag_hint(use_color_err, "run 'gtree --help' for usage");
                    return 2;
                }
                if (strcmp(val, "auto") == 0) color_mode = COLOR_AUTO;
                else if (strcmp(val, "always") == 0) color_mode = COLOR_ALWAYS;
                else if (strcmp(val, "never") == 0) color_mode = COLOR_NEVER;
                else {
                    diag_error(use_color_err, "invalid value '%s' for '--color' (expected auto, always, or never)", val);
                    diag_hint(use_color_err, "run 'gtree --help' for usage");
                    return 2;
                }
                continue;
            }
            if (match_opt_val(argc, argv, &i, "-i", "--input", &val, &missing)) {
                if (missing) {
                    diag_error(use_color_err, "option '%s' requires a file path (or '-' for stdin)", arg);
                    diag_hint(use_color_err, "run 'gtree --help' for usage");
                    return 2;
                }
                if (strcmp(val, "-") == 0) {
                    input_path = NULL;
                    force_stdin = 1;
                } else {
                    input_path = val;
                    force_stdin = 0;
                }
                continue;
            }
            if (match_opt_val(argc, argv, &i, "-g", "--gitignore", &val, &missing)) {
                if (missing) {
                    diag_error(use_color_err, "option '%s' requires a file path", arg);
                    diag_hint(use_color_err, "run 'gtree --help' for usage");
                    return 2;
                }
                gitignore_path = val;
                continue;
            }
            if (match_opt_val(argc, argv, &i, "-r", "--root", &val, &missing)) {
                if (missing) {
                    diag_error(use_color_err, "option '%s' requires a directory path", arg);
                    diag_hint(use_color_err, "run 'gtree --help' for usage");
                    return 2;
                }
                root_dir_arg = val;
                continue;
            }
            if (match_opt_val(argc, argv, &i, "-o", "--output", &val, &missing)) {
                if (missing) {
                    diag_error(use_color_err, "option '%s' requires a file path (or '-' for stdout)", arg);
                    diag_hint(use_color_err, "run 'gtree --help' for usage");
                    return 2;
                }
                output_path = (strcmp(val, "-") == 0) ? NULL : val;
                continue;
            }
        }

        diag_error(use_color_err, "unrecognized argument '%s'", arg);
        diag_hint(use_color_err, "run 'gtree --help' for usage");
        return 2;
    }

    if (show_help) {
        print_usage(stdout, should_use_color(stdout, color_mode, 0));
        return 0;
    }
    if (show_version) {
        printf("gtree %s\n", GTREE_VERSION);
        return 0;
    }

    use_color_err = should_use_color(stderr, color_mode, 1);

    /* Where the .gitignore path came from, or NULL if nobody asked for a
     * particular one. It matters because a file that is merely absent is
     * normal, while a file somebody named and that is not there is a typo. */
    if (gitignore_path) {
        gitignore_source = "-g";
    } else {
        gitignore_path = getenv("GTREE_GITIGNORE");
        if (gitignore_path && gitignore_path[0] != '\0') {
            gitignore_source = "GTREE_GITIGNORE";
        } else {
            gitignore_path = NULL;
        }
    }
    if (!gitignore_path) {
        gitignore_path = ".gitignore";
    }

    /* An unreadable .gitignore used to be treated exactly like an empty one:
     * gtree printed the whole tree, filtered nothing, and exited 0. A
     * misspelt -g therefore produced a listing that looked filtered and was
     * not, with nothing on stderr to say so -- the worst possible failure for
     * a tool whose entire job is leaving things out. Absence is still fine
     * when nobody named a file; it is only an error when they did. */
    if (gitignore_source) {
        FILE *probe = fopen(gitignore_path, "rb");
        if (!probe) {
            diag_error(use_color_err, "cannot read the .gitignore named by %s: '%s'",
                       gitignore_source, gitignore_path);
            diag_hint(use_color_err, "refusing to print an unfiltered tree that would look filtered");
            return 1;
        }
        fclose(probe);
    }

    if (input_path) {
        in = fopen(input_path, "rb");
        if (!in) {
            diag_error(use_color_err, "could not open input file '%s'", input_path);
            return 1;
        }
    }

    {
        FILE *auto_pipe = NULL;
        int used_auto_pipe = 0;

        if (!input_path && !force_stdin && gtree_isatty(gtree_fileno(stdin))) {
            /* No -i FILE and nothing piped in: rather than block waiting
             * on keyboard input, run `tree` / `tree /F /A` ourselves. */
            if (!quiet) {
                if (use_color_err) {
                    fprintf(stderr, ANSI_DIM "gtree: no input piped; running `%s`..." ANSI_RESET "\n",
                            GTREE_TREE_CMD);
                } else {
                    fprintf(stderr, "gtree: no input piped; running `%s`...\n", GTREE_TREE_CMD);
                }
            }
            auto_pipe = gtree_popen(GTREE_TREE_CMD, "r");
            if (!auto_pipe) {
                diag_error(use_color_err, "could not run `%s` (is it installed and on PATH?)",
                           GTREE_TREE_CMD);
                diag_hint(use_color_err, "pipe it in yourself (e.g. `%s | gtree`) or pass -i FILE",
                          GTREE_TREE_CMD);
                return 1;
            }
            in = auto_pipe;
            used_auto_pipe = 1;
        }

        root = tree_parse(in, &style, verbose && !quiet);

        if (auto_pipe) gtree_pclose(auto_pipe);
        else if (in != stdin) fclose(in);

        /* Replace generic "C:." or "." with the actual folder name when
         * gtree ran `tree` itself on the current directory. */
        if (used_auto_pipe && root && is_generic_cwd_root(root->name)) {
            char *folder = cwd_basename();
            if (folder && folder[0] != '\0') {
                free(root->name);
                root->name = folder;
            } else {
                free(folder);
            }
        }
    }

    if (!root) {
        diag_error(use_color_err, "no tree data could be parsed from the input");
        diag_hint(use_color_err, "pipe `tree` output into gtree, e.g. `%s | gtree`, or pass -i FILE",
                  GTREE_TREE_CMD);
        return 1;
    }

    root_ignores = ignore_list_load(gitignore_path);
    if (!root_ignores) {
        diag_error(use_color_err, "out of memory loading '%s'", gitignore_path);
        tree_free(root);
        return 1;
    }
    if (verbose && !quiet) {
        fprintf(stderr, "gtree: using gitignore '%s' (%d pattern%s)\n",
                gitignore_path, root_ignores->count, root_ignores->count == 1 ? "" : "s");
    }

    if (!root_dir_arg) {
        inferred_root_dir = dirname_of_path(gitignore_path);
        root_dir_arg = inferred_root_dir; /* may be NULL on OOM; chain just won't do nested lookups */
    }
    if (verbose && !quiet && root_dir_arg) {
        fprintf(stderr, "gtree: looking for nested .gitignore files under '%s'\n", root_dir_arg);
    }

    chain = ignore_chain_new(root_dir_arg, root_ignores);
    if (!chain) {
        diag_error(use_color_err, "out of memory building ignore chain");
        ignore_list_free(root_ignores);
        free(inferred_root_dir);
        tree_free(root);
        return 1;
    }

    tree_filter(root, chain, &dirs, &files);

    if (verbose && !quiet) {
        fprintf(stderr, "gtree: applied %d nested .gitignore file%s in addition to the root one\n",
                chain->total_nested_hit, chain->total_nested_hit == 1 ? "" : "s");
    }

    /* Nested .gitignore files are found on disk, but the tree text is just
     * text: it may have been captured on another machine or before a rename.
     * When the two disagree the lookups quietly find nothing, and the only
     * sign is rules that appear not to work. Say so once, not per directory,
     * and on stderr so a redirected listing is unaffected. */
    if (!quiet && chain->dirs_not_on_disk > 0) {
        const char *where = root_dir_arg ? root_dir_arg : ".";
        if (chain->dirs_not_on_disk == 1 && chain->dirs_looked_for == 1) {
            diag_warn(use_color_err,
                      "the one directory in the listing was not found under '%s', "
                      "so a .gitignore of its own could not be applied", where);
        } else {
            diag_warn(use_color_err,
                      "%d of the %d directories in the listing were not found under '%s', "
                      "so any .gitignore of their own could not be applied",
                      chain->dirs_not_on_disk, chain->dirs_looked_for, where);
        }
        diag_hint(use_color_err, "pass --root DIR pointing to the directory this listing was made from (or -q to silence)");
    }

    if (output_path) {
        out = fopen(output_path, "wb");
        if (!out) {
            diag_error(use_color_err, "could not open output file '%s'", output_path);
            ignore_chain_free(chain);
            free(inferred_root_dir);
            tree_free(root);
            return 1;
        }
    }

    if (files_only) {
#ifdef _WIN32
        if (out == stdout) {
            _setmode(_fileno(stdout), _O_BINARY);
        }
#endif
        tree_render_files(out, root, nul_delim ? '\0' : '\n');
    } else {
        use_color_out = output_path ? 0 : should_use_color(out, color_mode, 0);
        if (use_color_out) {
            fprintf(out, "\n" ANSI_DIM "%d director%s, %d file%s" ANSI_RESET "\n\n",
                    dirs, dirs == 1 ? "y" : "ies", files, files == 1 ? "" : "s");
        } else {
            fprintf(out, "\n%d director%s, %d file%s\n\n",
                    dirs, dirs == 1 ? "y" : "ies", files, files == 1 ? "" : "s");
        }
        tree_render_colored(out, root, style, use_color_out);
    }

    if (out != stdout) fclose(out);

    ignore_chain_free(chain);
    free(inferred_root_dir);
    tree_free(root);
    return 0;
}
