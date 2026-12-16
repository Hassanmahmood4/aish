/*
 * aish - AI-Assisted Linux Shell
 *
 * Phase 1: core shell
 *   - prompt loop showing the current directory
 *   - external commands via fork(), execvp(), waitpid()
 *   - built-ins: cd, exit, history, help
 *
 * Phase 2: pipes and redirection
 *   - tokenizer that understands |, <, >, >>, & and "quoted strings"
 *   - pipelines of any length: cmd1 | cmd2 | cmd3   (pipe, dup2)
 *   - input/output redirection: < file, > file, >> file   (open, dup2)
 *
 * Phase 3: signals and job control
 *   - Ctrl+C stops the running command, not the shell   (SIGINT)
 *   - Ctrl+Z pauses the running command                  (SIGTSTP)
 *   - background jobs with &, reaped via SIGCHLD
 *   - each job runs in its own process group             (setpgid)
 *   - the foreground job owns the terminal               (tcsetpgrp)
 *   - built-ins: jobs, fg, bg
 *
 * Phase 4: system information
 *   - sysinfo built-in that reads live data from the /proc filesystem:
 *     hostname, kernel, uptime, CPU usage, load, memory, processes
 *
 * Phase 5: AI mode
 *   - "ai: <request>" sends the request over HTTP (libcurl) to an Ollama
 *     server running a small language model on the host machine
 *   - the reply is cleaned down to one command and checked against a
 *     blocklist of dangerous commands
 *   - the command runs only after the user confirms, through the same
 *     fork/exec code as typed commands
 *   - expansion of *, ?, ~ (glob) and $VAR, and stderr redirection 2> and
 *     2>&1, so typical AI-suggested commands work
 *
 * Build: gcc -Wall -Wextra -o aish aish.c -lcurl
 * Run:   ./aish
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <curl/curl.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define MAX_LINE     1024
#define MAX_TOKENS   128
#define MAX_ARGS     64
#define MAX_CMDS     16
#define MAX_JOBS     32
#define HISTORY_SIZE 100

/* ---------- shell state ---------- */

static int   shell_interactive = 0;    /* 1 when attached to a terminal */
static pid_t shell_pgid;               /* the shell's own process group */
static struct termios shell_tmodes;    /* terminal settings to restore */

static volatile sig_atomic_t got_sigint  = 0;
static volatile sig_atomic_t got_sigchld = 0;

static int list_interrupted = 0;   /* Ctrl+C stops the rest of a && ; list */

/* ---------- history ---------- */

static char *history[HISTORY_SIZE];
static int history_count = 0;   /* entries currently stored */
static int history_total = 0;   /* entries ever added, for numbering */

static void history_add(const char *line)
{
    if (history_count == HISTORY_SIZE) {
        free(history[0]);
        memmove(history, history + 1, (HISTORY_SIZE - 1) * sizeof(char *));
        history_count--;
    }
    history[history_count++] = strdup(line);
    history_total++;
}

static void history_print(void)
{
    int first = history_total - history_count + 1;
    for (int i = 0; i < history_count; i++)
        printf("%5d  %s\n", first + i, history[i]);
}

static void history_free(void)
{
    for (int i = 0; i < history_count; i++)
        free(history[i]);
    history_count = 0;
}

/* ---------- job table ---------- */

typedef enum { JOB_RUNNING, JOB_STOPPED } JobState;

typedef struct {
    int      used;
    int      id;                /* job number shown as [1], [2], ... */
    pid_t    pgid;              /* process group of the whole pipeline */
    pid_t    pids[MAX_CMDS];
    int      nprocs;
    int      ndone;             /* processes that have finished */
    JobState state;
    int      changed;           /* stopped in the background, not yet reported */
    unsigned seq;               /* higher = more recent, used for the + marker */
    char     cmd[MAX_LINE];
} Job;

static Job jobs[MAX_JOBS];
static unsigned job_seq = 0;

/* Copies a job into the first free slot. Returns NULL if the table is full. */
static Job *job_add(const Job *j)
{
    for (int i = 0; i < MAX_JOBS; i++) {
        if (!jobs[i].used) {
            jobs[i] = *j;
            jobs[i].used = 1;
            jobs[i].id = i + 1;
            jobs[i].seq = ++job_seq;
            return &jobs[i];
        }
    }
    return NULL;
}

/* The most recent job, used when fg or bg is given no number. */
static Job *job_latest(void)
{
    Job *best = NULL;
    for (int i = 0; i < MAX_JOBS; i++)
        if (jobs[i].used && (best == NULL || jobs[i].seq > best->seq))
            best = &jobs[i];
    return best;
}

/* Accepts "2" or "%2". No argument means the most recent job. */
static Job *job_from_arg(const char *arg)
{
    if (arg == NULL)
        return job_latest();
    if (*arg == '%')
        arg++;
    int id = atoi(arg);
    if (id >= 1 && id <= MAX_JOBS && jobs[id - 1].used)
        return &jobs[id - 1];
    return NULL;
}

/* Records a status change reported by waitpid for one process. */
static void job_mark_process(pid_t pid, int status)
{
    for (int i = 0; i < MAX_JOBS; i++) {
        Job *j = &jobs[i];
        if (!j->used)
            continue;
        for (int k = 0; k < j->nprocs; k++) {
            if (j->pids[k] != pid)
                continue;
            if (WIFSTOPPED(status)) {
                if (j->state != JOB_STOPPED)
                    j->changed = 1;
                j->state = JOB_STOPPED;
            } else {
                j->ndone++;
            }
            return;
        }
    }
}

/* Collects finished or stopped background processes without blocking,
 * then reports and removes jobs that have completed. */
static void reap_jobs(void)
{
    int status;
    pid_t pid;

    while ((pid = waitpid(-1, &status, WNOHANG | WUNTRACED)) > 0)
        job_mark_process(pid, status);

    for (int i = 0; i < MAX_JOBS; i++) {
        Job *j = &jobs[i];
        if (!j->used)
            continue;
        if (j->ndone >= j->nprocs) {
            printf("[%d]   Done        %s\n", j->id, j->cmd);
            j->used = 0;
        } else if (j->changed) {
            printf("[%d]   Stopped     %s\n", j->id, j->cmd);
            j->changed = 0;
        }
    }
}

/* Blocks until every process in the job has finished or the job stops. */
static void wait_for_job(Job *j, int *interrupted, int *last_status)
{
    int status;
    pid_t pid;

    *last_status = 0;

    while (j->ndone < j->nprocs) {
        pid = waitpid(-j->pgid, &status, WUNTRACED);
        if (pid < 0) {
            if (errno == EINTR)
                continue;
            break;   /* no children left in this group */
        }

        if (WIFSTOPPED(status)) {
            j->state = JOB_STOPPED;
            /* collect stop reports from the rest of the pipeline */
            while ((pid = waitpid(-j->pgid, &status, WNOHANG | WUNTRACED)) > 0)
                if (!WIFSTOPPED(status))
                    j->ndone++;
            return;
        }

        j->ndone++;
        if (pid == j->pids[j->nprocs - 1])
            *last_status = status;   /* a pipeline's status is its last command's */
        if (WIFSIGNALED(status) && WTERMSIG(status) == SIGINT)
            *interrupted = 1;
    }
}

/* Gives the terminal to a job, waits for it, then takes the terminal back.
 * is_new: the job is not in the table yet (it was just started).
 * cont:   send SIGCONT first (used by fg on a stopped job). */
static int run_foreground(Job *j, int is_new, int cont)
{
    int interrupted = 0, last = 0;

    if (shell_interactive)
        tcsetpgrp(STDIN_FILENO, j->pgid);
    if (cont)
        kill(-j->pgid, SIGCONT);

    wait_for_job(j, &interrupted, &last);

    if (shell_interactive) {
        tcsetpgrp(STDIN_FILENO, shell_pgid);
        tcsetattr(STDIN_FILENO, TCSADRAIN, &shell_tmodes);
    }

    if (j->state == JOB_STOPPED && j->ndone < j->nprocs) {
        Job *saved = is_new ? job_add(j) : j;
        if (saved == NULL) {
            fprintf(stderr, "\naish: job table full, killing job\n");
            kill(-j->pgid, SIGKILL);
            return 1;
        }
        saved->seq = ++job_seq;
        saved->changed = 0;
        printf("\n[%d]+  Stopped     %s\n", saved->id, saved->cmd);
        return 128 + SIGTSTP;
    }

    if (interrupted) {
        printf("\n");     /* the terminal showed ^C; start the prompt on a new line */
        list_interrupted = 1;
    }
    if (!is_new)
        j->used = 0;      /* a job resumed with fg has now finished */

    /* exit status as a shell reports it: the program's exit code,
     * or 128 + the signal number if a signal ended it */
    if (WIFEXITED(last))
        return WEXITSTATUS(last);
    if (WIFSIGNALED(last))
        return 128 + WTERMSIG(last);
    return 0;
}

/* ---------- prompt ---------- */

static void print_prompt(void)
{
    char cwd[PATH_MAX];
    const char *home = getenv("HOME");

    if (getcwd(cwd, sizeof(cwd)) == NULL)
        strcpy(cwd, "?");

    /* show the home directory as ~ */
    size_t hlen = home ? strlen(home) : 0;
    if (home && strncmp(cwd, home, hlen) == 0 &&
        (cwd[hlen] == '\0' || cwd[hlen] == '/'))
        printf("aish:~%s$ ", cwd + hlen);
    else
        printf("aish:%s$ ", cwd);

    fflush(stdout);
}

/* ---------- tokenizer ---------- */

/* Operator tokens. They are compared by pointer, so a quoted "|"
 * typed by the user stays a normal argument, not a pipe. */
static char OP_PIPE[]   = "|";
static char OP_IN[]     = "<";
static char OP_OUT[]    = ">";
static char OP_APPEND[] = ">>";
static char OP_BG[]     = "&";
static char OP_ERR[]    = "2>";
static char OP_ERR2OUT[] = "2>&1";
static char OP_AND[]    = "&&";
static char OP_OR[]     = "||";
static char OP_SEMI[]   = ";";

/* Operators that separate the commands of a list: a && b || c ; d & */
static int is_list_op(const char *t)
{
    return t == OP_AND || t == OP_OR || t == OP_SEMI || t == OP_BG;
}

static int is_operator(const char *t)
{
    return t == OP_PIPE || t == OP_IN || t == OP_OUT || t == OP_APPEND ||
           t == OP_ERR || t == OP_ERR2OUT || is_list_op(t);
}

/* Storage for the text of normal tokens. The last MAX_TOKENS bytes are
 * kept free so every token always has room for its closing '\0'. */
static char token_buf[MAX_LINE * 4];
static char *const token_limit = token_buf + sizeof(token_buf) - MAX_TOKENS;

/* 1 if the token had quotes in it: quoted words are not glob-expanded. */
static int token_quoted[MAX_TOKENS];

static int is_var_start(char c)
{
    return isalpha((unsigned char)c) || c == '_';
}

/* Copies the value of $NAME into the token being built.
 * p points at the '$'. Returns the position after the variable name. */
static const char *expand_var(const char *p, char **out)
{
    char name[64];
    int k = 0;

    p++;   /* skip '$' */
    while (isalnum((unsigned char)*p) || *p == '_') {
        if (k < (int)sizeof(name) - 1)
            name[k++] = *p;
        p++;
    }
    name[k] = '\0';

    const char *value = getenv(name);
    if (value)
        while (*value && *out < token_limit)
            *(*out)++ = *value++;
    return p;
}

/* Splits a line into tokens. Operators do not need spaces around them,
 * so "ls|wc -l" and "echo hi>out.txt" both work. Text inside single
 * or double quotes is kept together as one argument. $VAR is replaced
 * by its value, except inside single quotes. */
static int tokenize(const char *line, char **tokens)
{
    int n = 0;
    char *out = token_buf;
    const char *p = line;

    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')
            p++;
        if (*p == '\0' || n >= MAX_TOKENS - 1)
            break;

        token_quoted[n] = 0;

        /* 2> file and 2>&1 redirect standard error (file descriptor 2) */
        if (p[0] == '2' && p[1] == '>') {
            if (p[2] == '&' && p[3] == '1') { tokens[n++] = OP_ERR2OUT; p += 4; }
            else                            { tokens[n++] = OP_ERR;     p += 2; }
            continue;
        }

        if (p[0] == '&' && p[1] == '&') { tokens[n++] = OP_AND; p += 2; continue; }
        if (p[0] == '|' && p[1] == '|') { tokens[n++] = OP_OR;  p += 2; continue; }
        if (*p == ';') { tokens[n++] = OP_SEMI; p++; continue; }
        if (*p == '|') { tokens[n++] = OP_PIPE; p++; continue; }
        if (*p == '<') { tokens[n++] = OP_IN;   p++; continue; }
        if (*p == '&') { tokens[n++] = OP_BG;   p++; continue; }
        if (*p == '>') {
            if (p[1] == '>') { tokens[n++] = OP_APPEND; p += 2; }
            else             { tokens[n++] = OP_OUT;    p++;    }
            continue;
        }

        /* a normal word, possibly with quoted parts */
        tokens[n] = out;
        while (*p && !strchr(" \t\r\n|<>&;", *p)) {
            if (*p == '\'') {
                /* single quotes: everything literal */
                token_quoted[n] = 1;
                p++;
                while (*p && *p != '\'') {
                    if (out < token_limit) *out++ = *p;
                    p++;
                }
                if (*p) p++;
            } else if (*p == '"') {
                /* double quotes: literal, but $VAR is still expanded */
                token_quoted[n] = 1;
                p++;
                while (*p && *p != '"') {
                    if (*p == '$' && is_var_start(p[1])) {
                        p = expand_var(p, &out);
                    } else {
                        if (out < token_limit) *out++ = *p;
                        p++;
                    }
                }
                if (*p) p++;
            } else if (*p == '$' && is_var_start(p[1])) {
                p = expand_var(p, &out);
            } else {
                if (out < token_limit) *out++ = *p;
                p++;
            }
        }
        *out++ = '\0';
        n++;
    }

    tokens[n] = NULL;
    return n;
}

/* ---------- parser ---------- */

typedef struct {
    char *argv[MAX_ARGS];
    int   argc;
    char *in_file;    /* < file  */
    char *out_file;   /* > file or >> file */
    int   append;     /* 1 for >> */
    char *err_file;   /* 2> file */
    int   err_to_out; /* 1 for 2>&1 */
} Command;

/* ---------- wildcard and ~ expansion ---------- */

/* glob() results stay allocated until the command has been started. */
static glob_t globs[MAX_TOKENS];
static int nglobs = 0;

static void free_globs(void)
{
    for (int i = 0; i < nglobs; i++)
        globfree(&globs[i]);
    nglobs = 0;
}

static int needs_glob(const char *word)
{
    return word[0] == '~' || strpbrk(word, "*?[") != NULL;
}

/* Adds a word to a command's arguments. Unquoted words with * ? [ or a
 * leading ~ are expanded to matching file names, as bash does.
 * A pattern with no match is passed on unchanged. */
static void add_word(Command *c, char *word, int quoted)
{
    if (!quoted && needs_glob(word) && nglobs < MAX_TOKENS) {
        glob_t *g = &globs[nglobs];
        if (glob(word, GLOB_NOCHECK | GLOB_TILDE, NULL, g) == 0) {
            nglobs++;
            for (size_t k = 0; k < g->gl_pathc && c->argc < MAX_ARGS - 1; k++)
                c->argv[c->argc++] = g->gl_pathv[k];
            return;
        }
        globfree(g);
    }
    if (c->argc < MAX_ARGS - 1)
        c->argv[c->argc++] = word;
}

/* Expands a file name used after < > >> 2> (first match only). */
static char *expand_path(char *word, int quoted)
{
    if (!quoted && needs_glob(word) && nglobs < MAX_TOKENS) {
        glob_t *g = &globs[nglobs];
        if (glob(word, GLOB_NOCHECK | GLOB_TILDE, NULL, g) == 0 && g->gl_pathc > 0) {
            nglobs++;
            return g->gl_pathv[0];
        }
        globfree(g);
    }
    return word;
}

/* Turns the tokens of one pipeline into commands separated by pipes.
 * quoted[i] says whether tokens[i] had quotes (quoted words are not expanded).
 * Returns the number of commands, or -1 on a syntax error. */
static int parse_pipeline(char **tokens, const int *quoted, int ntok, Command *cmds)
{
    int ncmd = 0;
    Command *c = &cmds[0];
    memset(c, 0, sizeof(*c));

    for (int i = 0; i < ntok; i++) {
        char *t = tokens[i];

        if (t == OP_PIPE) {
            if (c->argc == 0) {
                fprintf(stderr, "aish: syntax error near '|'\n");
                return -1;
            }
            c->argv[c->argc] = NULL;
            if (++ncmd >= MAX_CMDS) {
                fprintf(stderr, "aish: too many commands in pipeline\n");
                return -1;
            }
            c = &cmds[ncmd];
            memset(c, 0, sizeof(*c));
        } else if (is_list_op(t)) {
            fprintf(stderr, "aish: syntax error near '%s'\n", t);
            return -1;
        } else if (t == OP_ERR2OUT) {
            c->err_to_out = 1;
        } else if (t == OP_IN || t == OP_OUT || t == OP_APPEND || t == OP_ERR) {
            if (i + 1 >= ntok || is_operator(tokens[i + 1])) {
                fprintf(stderr, "aish: syntax error: missing file name after '%s'\n", t);
                return -1;
            }
            i++;
            char *file = expand_path(tokens[i], quoted[i]);
            if (t == OP_IN) {
                c->in_file = file;
            } else if (t == OP_ERR) {
                c->err_file = file;
            } else {
                c->out_file = file;
                c->append = (t == OP_APPEND);
            }
        } else {
            add_word(c, t, quoted[i]);
        }
    }

    if (c->argc == 0) {
        fprintf(stderr, "aish: syntax error: missing command\n");
        return -1;
    }
    c->argv[c->argc] = NULL;
    return ncmd + 1;
}

/* ---------- sysinfo: reads the /proc filesystem ---------- */

/* /proc is a virtual filesystem: its files are generated by the kernel
 * on every read, so each value below is live system state. */

static int read_first_line(const char *path, char *buf, size_t size)
{
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return -1;
    if (fgets(buf, (int)size, f) == NULL) {
        fclose(f);
        return -1;
    }
    fclose(f);
    buf[strcspn(buf, "\n")] = '\0';
    return 0;
}

/* Total and idle CPU time (in clock ticks) from the first line of /proc/stat. */
static int read_cpu_times(unsigned long long *total, unsigned long long *idle)
{
    char line[512];
    unsigned long long v[8] = { 0 };

    if (read_first_line("/proc/stat", line, sizeof(line)) < 0)
        return -1;
    int n = sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
                   &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]);
    if (n < 4)
        return -1;

    *total = 0;
    for (int i = 0; i < 8; i++)
        *total += v[i];
    *idle = v[3] + v[4];   /* idle + iowait */
    return 0;
}

/* CPU usage over a short interval: 1 - (idle time / total time). */
static double cpu_usage_percent(void)
{
    unsigned long long t1, i1, t2, i2;
    struct timespec pause = { 0, 200 * 1000 * 1000 };   /* 200 ms */

    if (read_cpu_times(&t1, &i1) < 0)
        return -1;
    nanosleep(&pause, NULL);
    if (read_cpu_times(&t2, &i2) < 0 || t2 == t1)
        return -1;
    return 100.0 * (1.0 - (double)(i2 - i1) / (double)(t2 - t1));
}

/* Looks up one "Key: value kB" line in a /proc file such as /proc/meminfo. */
static long read_kb_field(const char *path, const char *key)
{
    FILE *f = fopen(path, "r");
    char line[256], name[64];
    long value;

    if (f == NULL)
        return -1;
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%63[^:]: %ld", name, &value) == 2 && strcmp(name, key) == 0) {
            fclose(f);
            return value;
        }
    }
    fclose(f);
    return -1;
}

/* Every running process has a numbered directory in /proc. */
static int count_processes(void)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    int count = 0;

    if (d == NULL)
        return -1;
    while ((e = readdir(d)) != NULL) {
        const char *p = e->d_name;
        while (*p && isdigit((unsigned char)*p))
            p++;
        if (*p == '\0' && e->d_name[0] != '\0')
            count++;
    }
    closedir(d);
    return count;
}

/* Counts the "processor" entries in /proc/cpuinfo. */
static int count_cpus(void)
{
    FILE *f = fopen("/proc/cpuinfo", "r");
    char line[256];
    int count = 0;

    if (f == NULL)
        return -1;
    while (fgets(line, sizeof(line), f))
        if (strncmp(line, "processor", 9) == 0)
            count++;
    fclose(f);
    return count;
}

static void make_bar(double percent, char *out, int width)
{
    int filled = (int)(percent / 100.0 * width + 0.5);
    if (filled < 0) filled = 0;
    if (filled > width) filled = width;
    out[0] = '[';
    for (int i = 0; i < width; i++)
        out[i + 1] = i < filled ? '#' : '-';
    out[width + 1] = ']';
    out[width + 2] = '\0';
}

static void sysinfo_row(const char *label, const char *value, const char *source)
{
    printf("  %-13s %-42s %s\n", label, value, source);
}

/* Runs in a child process, so the shell's PID is the parent's PID. */
static void builtin_sysinfo(void)
{
    char buf[256], value[128], bar[32], path[64];

    printf("System information (live from /proc)\n");

    if (read_first_line("/proc/sys/kernel/hostname", buf, sizeof(buf)) == 0)
        sysinfo_row("Hostname", buf, "/proc/sys/kernel/hostname");

    if (read_first_line("/proc/sys/kernel/osrelease", buf, sizeof(buf)) == 0)
        sysinfo_row("Kernel", buf, "/proc/sys/kernel/osrelease");

    double up;
    if (read_first_line("/proc/uptime", buf, sizeof(buf)) == 0 &&
        sscanf(buf, "%lf", &up) == 1) {
        long s = (long)up;
        snprintf(value, sizeof(value), "%ldd %ldh %ldm", s / 86400, (s % 86400) / 3600, (s % 3600) / 60);
        sysinfo_row("Uptime", value, "/proc/uptime");
    }

    int cpus = count_cpus();
    double usage = cpu_usage_percent();
    if (cpus > 0 && usage >= 0) {
        make_bar(usage, bar, 20);
        snprintf(value, sizeof(value), "%d cores, %.1f%% used %s", cpus, usage, bar);
        sysinfo_row("CPU", value, "/proc/cpuinfo, /proc/stat");
    }

    double l1, l5, l15;
    int running = 0, threads = 0;
    if (read_first_line("/proc/loadavg", buf, sizeof(buf)) == 0 &&
        sscanf(buf, "%lf %lf %lf %d/%d", &l1, &l5, &l15, &running, &threads) == 5) {
        snprintf(value, sizeof(value), "%.2f  %.2f  %.2f  (1, 5, 15 min)", l1, l5, l15);
        sysinfo_row("Load average", value, "/proc/loadavg");
    }

    long mem_total = read_kb_field("/proc/meminfo", "MemTotal");
    long mem_avail = read_kb_field("/proc/meminfo", "MemAvailable");
    if (mem_total > 0 && mem_avail >= 0) {
        double used_pct = 100.0 * (double)(mem_total - mem_avail) / (double)mem_total;
        make_bar(used_pct, bar, 20);
        snprintf(value, sizeof(value), "%.1f / %.1f GiB (%.0f%%) %s",
                 (mem_total - mem_avail) / 1048576.0, mem_total / 1048576.0, used_pct, bar);
        sysinfo_row("Memory", value, "/proc/meminfo");
    }

    int procs = count_processes();
    if (procs >= 0) {
        snprintf(value, sizeof(value), "%d processes, %d running now", procs, running);
        sysinfo_row("Processes", value, "/proc/[pid]/, /proc/loadavg");
    }

    pid_t shell_pid = getppid();
    snprintf(path, sizeof(path), "/proc/%d/status", (int)shell_pid);
    long rss = read_kb_field(path, "VmRSS");
    if (rss >= 0) {
        snprintf(value, sizeof(value), "PID %d, using %ld KiB of memory", (int)shell_pid, rss);
        sysinfo_row("This shell", value, path);
    }
}

/* ---------- built-ins ---------- */

/* Returns 0 on success and 1 on failure, like a program's exit status. */
static int builtin_cd(char **argv)
{
    const char *dir = argv[1] ? argv[1] : getenv("HOME");

    if (dir == NULL) {
        fprintf(stderr, "aish: cd: HOME not set\n");
        return 1;
    }
    if (chdir(dir) != 0) {
        fprintf(stderr, "aish: cd: %s: %s\n", dir, strerror(errno));
        return 1;
    }
    return 0;
}

static void builtin_help(void)
{
    printf("aish - AI-Assisted Linux Shell\n");
    printf("Built-in commands:\n");
    printf("  cd [dir]     change directory (default: home)\n");
    printf("  history      list previous commands\n");
    printf("  sysinfo      show live system information from /proc\n");
    printf("  jobs         list background and stopped jobs\n");
    printf("  fg [n]       bring job n to the foreground\n");
    printf("  bg [n]       resume stopped job n in the background\n");
    printf("  help         show this message\n");
    printf("  exit [code]  leave the shell\n");
    printf("Operators:\n");
    printf("  cmd1 | cmd2  send the output of cmd1 into cmd2\n");
    printf("  cmd < file   read input from file\n");
    printf("  cmd > file   write output to file (overwrite)\n");
    printf("  cmd >> file  write output to file (append)\n");
    printf("  cmd &        run cmd in the background\n");
    printf("  cmd 2> file  write errors to file\n");
    printf("  cmd 2>&1     send errors to the same place as output\n");
    printf("  a && b       run b only if a succeeded\n");
    printf("  a || b       run b only if a failed\n");
    printf("  a ; b        run a, then b\n");
    printf("  *.c  ~  $HOME  wildcards, home folder and variables are expanded\n");
    printf("AI mode:\n");
    printf("  ai: <request>  ask the AI for a command, e.g.  ai: show free disk space\n");
    printf("                 the command is shown first and runs only if you type y\n");
    printf("  AISH_HOST      Ollama address (default %s)\n", "http://192.168.64.1:11434");
    printf("  AISH_MODEL     model name (default %s)\n", "qwen2.5-coder:3b");
    printf("Keys:\n");
    printf("  Ctrl+C       stop the running command\n");
    printf("  Ctrl+Z       pause the running command (resume with fg or bg)\n");
    printf("  Ctrl+D       leave the shell\n");
}

static void builtin_jobs(void)
{
    Job *latest = job_latest();
    for (int i = 0; i < MAX_JOBS; i++) {
        Job *j = &jobs[i];
        if (!j->used)
            continue;
        printf("[%d]%c  %-10s  %s\n", j->id, j == latest ? '+' : ' ',
               j->state == JOB_STOPPED ? "Stopped" : "Running", j->cmd);
    }
}

static int builtin_fg(char **argv)
{
    Job *j = job_from_arg(argv[1]);
    if (j == NULL) {
        fprintf(stderr, "aish: fg: no such job\n");
        return 1;
    }
    printf("%s\n", j->cmd);
    fflush(stdout);
    j->state = JOB_RUNNING;
    j->changed = 0;
    return run_foreground(j, 0, 1);
}

static int builtin_bg(char **argv)
{
    Job *j = job_from_arg(argv[1]);
    if (j == NULL) {
        fprintf(stderr, "aish: bg: no such job\n");
        return 1;
    }
    if (j->state == JOB_RUNNING) {
        fprintf(stderr, "aish: bg: job %d is already running\n", j->id);
        return 1;
    }
    j->state = JOB_RUNNING;
    j->changed = 0;
    kill(-j->pgid, SIGCONT);
    printf("[%d]+  %s &\n", j->id, j->cmd);
    return 0;
}

static void shell_exit(int code)
{
    /* hang up any jobs still running, as a real shell does */
    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i].used) {
            kill(-jobs[i].pgid, SIGHUP);
            kill(-jobs[i].pgid, SIGCONT);
        }
    }
    history_free();
    curl_global_cleanup();
    exit(code);
}

/* Built-ins that change the shell itself run in the shell process.
 * Returns 1 if handled, and puts the built-in's exit status in *status. */
static int run_parent_builtin(char **argv, int *status)
{
    static int exit_warned = 0;

    if (strcmp(argv[0], "exit") == 0) {
        int stopped = 0;
        for (int i = 0; i < MAX_JOBS; i++)
            if (jobs[i].used && jobs[i].state == JOB_STOPPED)
                stopped = 1;
        if (stopped && !exit_warned) {
            fprintf(stderr, "aish: there are stopped jobs (type exit again to quit)\n");
            exit_warned = 1;
            *status = 1;
            return 1;
        }
        shell_exit(argv[1] ? atoi(argv[1]) : 0);
    }
    exit_warned = 0;

    if (strcmp(argv[0], "cd") == 0)   { *status = builtin_cd(argv); return 1; }
    if (strcmp(argv[0], "jobs") == 0) { reap_jobs(); builtin_jobs(); *status = 0; return 1; }
    if (strcmp(argv[0], "fg") == 0)   { *status = builtin_fg(argv); return 1; }
    if (strcmp(argv[0], "bg") == 0)   { *status = builtin_bg(argv); return 1; }
    return 0;
}

/* Built-ins that only print run in a child process inside a pipeline,
 * so their output can be piped or redirected: history | grep cd.
 * Returns 1 if handled. */
static int run_child_builtin(char **argv)
{
    if (strcmp(argv[0], "history") == 0) { history_print(); return 1; }
    if (strcmp(argv[0], "help") == 0)    { builtin_help();  return 1; }
    if (strcmp(argv[0], "jobs") == 0)    { builtin_jobs();  return 1; }
    if (strcmp(argv[0], "sysinfo") == 0) { builtin_sysinfo(); return 1; }
    if (strcmp(argv[0], "cd") == 0 || strcmp(argv[0], "fg") == 0 ||
        strcmp(argv[0], "bg") == 0)      { return 1; }   /* no effect in a pipeline */
    if (strcmp(argv[0], "exit") == 0)    { _exit(argv[1] ? atoi(argv[1]) : 0); }
    return 0;
}

/* ---------- redirection ---------- */

/* Called in the child: points stdin/stdout at the requested files. */
static int apply_redirects(const Command *c)
{
    if (c->in_file) {
        int fd = open(c->in_file, O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "aish: %s: %s\n", c->in_file, strerror(errno));
            return -1;
        }
        dup2(fd, STDIN_FILENO);
        close(fd);
    }

    if (c->out_file) {
        int flags = O_WRONLY | O_CREAT | (c->append ? O_APPEND : O_TRUNC);
        int fd = open(c->out_file, flags, 0644);
        if (fd < 0) {
            fprintf(stderr, "aish: %s: %s\n", c->out_file, strerror(errno));
            return -1;
        }
        dup2(fd, STDOUT_FILENO);
        close(fd);
    }

    if (c->err_file) {
        int fd = open(c->err_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) {
            fprintf(stderr, "aish: %s: %s\n", c->err_file, strerror(errno));
            return -1;
        }
        dup2(fd, STDERR_FILENO);
        close(fd);
    }

    if (c->err_to_out)
        dup2(STDOUT_FILENO, STDERR_FILENO);   /* 2>&1: errors go where output goes */

    return 0;
}

/* ---------- signals ---------- */

static void on_sigint(int sig)
{
    (void)sig;
    got_sigint = 1;
    ssize_t r = write(STDOUT_FILENO, "\n", 1);   /* write() is safe in a handler */
    (void)r;
}

static void on_sigchld(int sig)
{
    (void)sig;
    got_sigchld = 1;   /* finished jobs are reported before the next prompt */
}

/* The shell itself must survive Ctrl+C and Ctrl+Z. */
static void setup_shell_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sigemptyset(&sa.sa_mask);

    /* no SA_RESTART: Ctrl+C at the prompt interrupts fgets so the
     * typed line is thrown away and a fresh prompt is shown */
    sa.sa_handler = on_sigint;
    sa.sa_flags = 0;
    sigaction(SIGINT, &sa, NULL);

    sa.sa_handler = on_sigchld;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGCHLD, &sa, NULL);

    sa.sa_handler = SIG_IGN;
    sa.sa_flags = 0;
    sigaction(SIGQUIT, &sa, NULL);   /* Ctrl+\ */
    sigaction(SIGTSTP, &sa, NULL);   /* Ctrl+Z */
    sigaction(SIGTTIN, &sa, NULL);   /* background read from terminal */
    sigaction(SIGTTOU, &sa, NULL);   /* background write to terminal settings */
}

/* Child processes get the normal behaviour back before running a command. */
static void reset_child_signals(void)
{
    signal(SIGINT,  SIG_DFL);
    signal(SIGQUIT, SIG_DFL);
    signal(SIGTSTP, SIG_DFL);
    signal(SIGTTIN, SIG_DFL);
    signal(SIGTTOU, SIG_DFL);
    signal(SIGCHLD, SIG_DFL);
}

/* Puts the shell in its own process group and takes control of the terminal. */
static void init_shell(void)
{
    shell_interactive = isatty(STDIN_FILENO);

    if (shell_interactive) {
        /* if we were started in the background, wait until we are in front */
        while (tcgetpgrp(STDIN_FILENO) != (shell_pgid = getpgrp()))
            kill(-shell_pgid, SIGTTIN);
    }

    setup_shell_signals();

    if (shell_interactive) {
        shell_pgid = getpid();
        setpgid(shell_pgid, shell_pgid);
        tcsetpgrp(STDIN_FILENO, shell_pgid);
        tcgetattr(STDIN_FILENO, &shell_tmodes);
    }
}

/* ---------- executor ---------- */

/* Runs one or more commands connected by pipes, as one job, and returns
 * its exit status (0 for a job started in the background).
 * All processes of the job share one process group, so Ctrl+C and
 * Ctrl+Z reach every process in the pipeline and never the shell. */
static int run_pipeline(Command *cmds, int n, int background, const char *cmdline)
{
    Job job;
    memset(&job, 0, sizeof(job));
    job.state = JOB_RUNNING;
    snprintf(job.cmd, sizeof(job.cmd), "%s", cmdline);

    int prev_read = -1;   /* read end of the previous pipe */

    fflush(stdout);       /* avoid children inheriting unflushed output */

    for (int i = 0; i < n; i++) {
        int fd[2] = { -1, -1 };

        if (i < n - 1 && pipe(fd) < 0) {
            perror("aish: pipe");
            break;
        }

        pid_t pid = fork();
        if (pid < 0) {
            perror("aish: fork");
            if (fd[0] != -1) { close(fd[0]); close(fd[1]); }
            break;
        }

        if (pid == 0) {
            /* ----- child ----- */
            pid_t pgid = job.pgid ? job.pgid : getpid();
            setpgid(0, pgid);
            if (!background && shell_interactive)
                tcsetpgrp(STDIN_FILENO, pgid);
            reset_child_signals();

            if (prev_read != -1) {
                dup2(prev_read, STDIN_FILENO);
                close(prev_read);
            }
            if (i < n - 1) {
                close(fd[0]);
                dup2(fd[1], STDOUT_FILENO);
                close(fd[1]);
            }
            if (apply_redirects(&cmds[i]) < 0)
                _exit(1);

            if (run_child_builtin(cmds[i].argv)) {
                fflush(stdout);
                _exit(0);
            }

            execvp(cmds[i].argv[0], cmds[i].argv);
            /* only reached if execvp failed */
            if (errno == ENOENT)
                fprintf(stderr, "aish: command not found: %s\n", cmds[i].argv[0]);
            else
                fprintf(stderr, "aish: %s: %s\n", cmds[i].argv[0], strerror(errno));
            _exit(127);
        }

        /* ----- parent ----- */
        if (job.pgid == 0)
            job.pgid = pid;           /* first process leads the group */
        setpgid(pid, job.pgid);       /* set here too, to avoid a race */
        job.pids[job.nprocs++] = pid;

        if (prev_read != -1)
            close(prev_read);
        if (i < n - 1) {
            close(fd[1]);         /* parent never writes into the pipe */
            prev_read = fd[0];    /* next command reads from here */
        }
    }

    if (prev_read != -1)
        close(prev_read);

    if (job.nprocs == 0)
        return 1;

    if (background) {
        Job *j = job_add(&job);
        if (j == NULL) {
            fprintf(stderr, "aish: job table full\n");
            return 1;
        }
        printf("[%d] %d\n", j->id, (int)job.pids[job.nprocs - 1]);
        return 0;
    }
    return run_foreground(&job, 1, 0);
}

/* Tokenizes, parses and runs one command line. Used for typed
 * commands and for commands suggested by the AI. */
/* Runs one part of a command list (one pipeline) and returns its exit status. */
static int run_segment(char **tokens, const int *quoted, int ntok, int background)
{
    Command cmds[MAX_CMDS];
    char text[MAX_LINE];
    size_t len = 0;
    int status;

    /* the part's own text, shown by jobs and job messages */
    text[0] = '\0';
    for (int i = 0; i < ntok && len < sizeof(text) - 1; i++)
        len += (size_t)snprintf(text + len, sizeof(text) - len, "%s%s", i ? " " : "", tokens[i]);
    if (background && len < sizeof(text) - 3)
        strcat(text, " &");

    int ncmd = parse_pipeline(tokens, quoted, ntok, cmds);
    if (ncmd < 0)
        return 2;   /* syntax error */

    /* lone cd, exit, jobs, fg, bg must run in the shell process itself */
    if (ncmd == 1 && run_parent_builtin(cmds[0].argv, &status))
        return status;
    return run_pipeline(cmds, ncmd, background, text);
}

/* Tokenizes and runs one command line, which may be a list:
 *   a && b   b runs only if a succeeded (exit status 0)
 *   a || b   b runs only if a failed (exit status not 0)
 *   a ; b    b runs after a, whatever happened
 *   a & b    a runs in the background, b starts at once
 * Used for typed commands and for commands suggested by the AI. */
static void execute_line(const char *line)
{
    char *tokens[MAX_TOKENS];

    int ntok = tokenize(line, tokens);
    if (ntok == 0)
        return;

    /* check the whole list before running any of it */
    for (int i = 0; i < ntok; i++) {
        if (!is_list_op(tokens[i]))
            continue;
        if (i == 0 || is_list_op(tokens[i - 1])) {
            fprintf(stderr, "aish: syntax error near '%s'\n", tokens[i]);
            return;
        }
        if ((tokens[i] == OP_AND || tokens[i] == OP_OR) && i == ntok - 1) {
            fprintf(stderr, "aish: syntax error: missing command after '%s'\n", tokens[i]);
            return;
        }
    }

    int status = 0;
    char *prev_op = NULL;   /* the operator before the current part */
    int i = 0;
    list_interrupted = 0;

    while (i < ntok && !list_interrupted) {
        int start = i;
        while (i < ntok && !is_list_op(tokens[i]))
            i++;
        char *op = i < ntok ? tokens[i] : NULL;

        /* && skips the part after a failure, || after a success; a skipped
         * part leaves the status as it was, so a && b || c still works */
        int skip = (prev_op == OP_AND && status != 0) ||
                   (prev_op == OP_OR && status == 0);
        if (!skip)
            status = run_segment(tokens + start, token_quoted + start, i - start, op == OP_BG);

        prev_op = op;
        if (op != NULL)
            i++;
    }
    free_globs();
}

/* ---------- AI mode ---------- */

/* The model runs in Ollama on the host machine (the Mac). The shell
 * talks to it over HTTP: a client-server form of inter-process
 * communication between two machines. */

#define AI_DEFAULT_HOST  "http://192.168.64.1:11434"
#define AI_DEFAULT_MODEL "qwen2.5-coder:3b"

static const char *AI_SYSTEM =
    "You translate the user's request into one Linux shell command for Ubuntu. "
    "Answer only the latest request. "
    "Reply with the command only, on one line, with no explanation and no markdown. "
    "You may use pipes (|), redirection (<, >, >>, 2>), and && to run several commands in order. "
    "When several commands use the same folder or file, write its path the same way each time. "
    "Do not use sudo or subshells. "
    "The last message starts with context: the current folder, the files in it and the "
    "commands run recently. Use it to work out which file or folder words like this, it "
    "or the file you made refer to. A name written in the request can always be used, "
    "even if it is not in the file list. Never make up a name that appears in neither the "
    "request nor the context. Only when the request says this, it or that, and the context "
    "does not show what is meant, reply exactly: echo \"Please name the file or folder\"";

/* Example question/answer pairs, sent as separate chat turns.
 * Small models copy this format much more reliably than a block of text. */
static const char *AI_EXAMPLES[][2] = {
    { "list all files including hidden ones",            "ls -a" },
    { "show free disk space",                            "df -h" },
    { "list the python files in this folder",            "ls *.py" },
    { "find files bigger than 100MB in my home folder",  "find ~ -size +100M" },
    { "show the 5 processes using the most memory",      "ps aux --sort=-%mem | head -n 6" },
    { "is there a file or folder called photos here",   "ls -d photos" },
    { "make a folder called notes with an empty file todo.txt in it, then list it",
      "mkdir -p notes && touch notes/todo.txt && ls notes" },
    { NULL, NULL }
};

/* Commands the AI is never allowed to run, matched as substrings. */
static const char *AI_BLOCKLIST[] = {
    "rm -rf /", "rm -rf ~", "rm -rf *", "rm -fr", "rm -r /",
    "mkfs", "dd if=", "of=/dev/", ">/dev/sd", "> /dev/sd", ">/dev/nvme", "> /dev/nvme",
    ":(){", "shutdown", "reboot", "poweroff", "halt", "init 0", "init 6",
    "chmod -R 777 /", "chown -R", "kill -9 -1", "killall", "sudo", "su -", "su root",
    "mv / ", "> /etc/", ">/etc/", "crontab -r",
    NULL
};

typedef struct {
    char  *data;
    size_t len;
} Buffer;

/* libcurl calls this with each piece of the HTTP reply. */
static size_t on_http_data(void *ptr, size_t size, size_t nmemb, void *userdata)
{
    Buffer *b = userdata;
    size_t n = size * nmemb;
    char *grown = realloc(b->data, b->len + n + 1);
    if (grown == NULL)
        return 0;
    b->data = grown;
    memcpy(b->data + b->len, ptr, n);
    b->len += n;
    b->data[b->len] = '\0';
    return n;
}

/* Called regularly during the request: returning non-zero cancels it,
 * so Ctrl+C while waiting for the model works. */
static int on_http_progress(void *p, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
    (void)p; (void)a; (void)b; (void)c; (void)d;
    return got_sigint ? 1 : 0;
}

/* Writes src as the inside of a JSON string. */
static void json_escape(const char *src, char *dst, size_t size)
{
    size_t j = 0;
    for (; *src && j + 7 < size; src++) {
        unsigned char ch = (unsigned char)*src;
        if (ch == '"' || ch == '\\') { dst[j++] = '\\'; dst[j++] = (char)ch; }
        else if (ch == '\n')         { dst[j++] = '\\'; dst[j++] = 'n'; }
        else if (ch == '\t')         { dst[j++] = '\\'; dst[j++] = 't'; }
        else if (ch < 0x20)          { j += (size_t)snprintf(dst + j, size - j, "\\u%04x", ch); }
        else                         { dst[j++] = (char)ch; }
    }
    dst[j] = '\0';
}

/* Pulls the string value of "name" out of Ollama's JSON reply and decodes
 * escapes such as \n, \" and \u003e (Ollama writes > as \u003e). */
static int json_get_string(const char *json, const char *name, char *out, size_t size)
{
    char key[64];
    snprintf(key, sizeof(key), "\"%s\"", name);
    const char *p = strstr(json, key);
    size_t j = 0;

    if (p == NULL)
        return -1;
    p += strlen(key);
    while (isspace((unsigned char)*p)) p++;
    if (*p++ != ':')
        return -1;
    while (isspace((unsigned char)*p)) p++;
    if (*p++ != '"')
        return -1;

    while (*p && *p != '"' && j + 1 < size) {
        if (*p == '\\' && p[1]) {
            p++;
            if (*p == 'n') {
                out[j++] = '\n';
            } else if (*p == 't') {
                out[j++] = '\t';
            } else if (*p == 'r') {
                /* skip */
            } else if (*p == 'u') {
                unsigned v = 0;
                if (sscanf(p + 1, "%4x", &v) == 1) {
                    out[j++] = v < 0x80 ? (char)v : '?';
                    p += 4;
                }
            } else {
                out[j++] = *p;   /* \" \\ \/ */
            }
            p++;
        } else {
            out[j++] = *p++;
        }
    }
    out[j] = '\0';
    return 0;
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s))
        s++;
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1]))
        s[--len] = '\0';
    return s;
}

/* Reduces the model's reply to one command: skips ``` fence lines,
 * removes "Command:", "$ " and backticks, keeps the first real line. */
static void clean_command(const char *raw, char *out, size_t size)
{
    const char *line = raw;
    out[0] = '\0';

    while (*line) {
        const char *eol = strchr(line, '\n');
        size_t len = eol ? (size_t)(eol - line) : strlen(line);
        char buf[MAX_LINE];

        if (len >= sizeof(buf))
            len = sizeof(buf) - 1;
        memcpy(buf, line, len);
        buf[len] = '\0';

        char *s = trim(buf);
        if (strncmp(s, "```", 3) != 0) {
            if (strncmp(s, "Command:", 8) == 0)
                s = trim(s + 8);
            if (s[0] == '$' && s[1] == ' ')
                s = trim(s + 2);
            while (*s == '`')
                s++;
            size_t n = strlen(s);
            while (n > 0 && s[n - 1] == '`')
                s[--n] = '\0';
            s = trim(s);
            if (*s) {
                snprintf(out, size, "%s", s);
                return;
            }
        }
        if (eol == NULL)
            break;
        line = eol + 1;
    }
}

/* Returns the blocklist entry the command matches, or NULL if it is allowed.
 * Repeated spaces are collapsed first, so "rm  -rf  /" is still caught. */
static const char *ai_blocked_rule(const char *cmd)
{
    char norm[MAX_LINE];
    size_t j = 0;
    int last_space = 0;

    for (const char *p = cmd; *p && j + 1 < sizeof(norm); p++) {
        int space = isspace((unsigned char)*p);
        if (space && last_space)
            continue;
        norm[j++] = space ? ' ' : *p;
        last_space = space;
    }
    norm[j] = '\0';

    for (int i = 0; AI_BLOCKLIST[i] != NULL; i++)
        if (strstr(norm, AI_BLOCKLIST[i]))
            return AI_BLOCKLIST[i];
    return NULL;
}

/* ---------- AI safety: commands that change files ---------- */

/* What a suggested command would change, worked out before it runs. */
typedef struct {
    int  changes;         /* 1 if it deletes, moves or overwrites anything */
    int  existing;        /* affected paths that exist now */
    int  unknown;         /* 1 if the targets can't be listed (find -delete) */
    int  shown;           /* lines in report */
    char report[2048];    /* "deletes: myfolder (folder)" lines */
    char missing[512];    /* targets that don't exist */
} ChangeCheck;

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int is_delete_program(const char *word)
{
    const char *b = base_name(word);
    return strcmp(b, "rm") == 0 || strcmp(b, "rmdir") == 0 || strcmp(b, "unlink") == 0 ||
           strcmp(b, "shred") == 0 || strcmp(b, "truncate") == 0;
}

/* Expands one argument the way the shell will (*, ?, ~) and records,
 * for each path, whether it exists and whether it is a file or folder. */
static void check_target(ChangeCheck *c, const char *arg, int quoted, const char *verb,
                         int only_if_exists)
{
    glob_t g;
    int expanded = !quoted && needs_glob(arg) &&
                   glob(arg, GLOB_NOCHECK | GLOB_TILDE, NULL, &g) == 0;
    size_t count = expanded ? g.gl_pathc : 1;

    for (size_t k = 0; k < count; k++) {
        const char *path = expanded ? g.gl_pathv[k] : arg;
        struct stat st;

        if (lstat(path, &st) != 0) {
            if (!only_if_exists) {
                size_t ml = strlen(c->missing);
                snprintf(c->missing + ml, sizeof(c->missing) - ml, "%s%s", ml ? ", " : "", path);
            }
            continue;
        }

        c->changes = 1;
        c->existing++;
        if (c->shown < 10) {
            size_t rl = strlen(c->report);
            snprintf(c->report + rl, sizeof(c->report) - rl, "  %s: %s (%s)\n", verb, path,
                     S_ISDIR(st.st_mode) ? "folder" : "file");
            c->shown++;
        }
    }
    if (expanded)
        globfree(&g);
}

/* Looks at one command of a suggested line: rm, rmdir, unlink, shred,
 * truncate and mv change files, and so does find with -delete or -exec rm. */
static void check_command(ChangeCheck *c, char **words, const int *quoted, int nw)
{
    if (nw == 0)
        return;
    const char *prog = base_name(words[0]);

    if (is_delete_program(words[0])) {
        c->changes = 1;
        for (int i = 1; i < nw; i++)
            if (words[i][0] != '-')
                check_target(c, words[i], quoted[i], "deletes", 0);
    } else if (strcmp(prog, "mv") == 0) {
        int args[MAX_ARGS], na = 0;
        for (int i = 1; i < nw && na < MAX_ARGS; i++)
            if (words[i][0] != '-')
                args[na++] = i;
        c->changes = 1;
        for (int k = 0; k + 1 < na; k++)
            check_target(c, words[args[k]], quoted[args[k]], "moves", 0);
        if (na >= 2)   /* the destination is replaced if it is an existing file */
            check_target(c, words[args[na - 1]], quoted[args[na - 1]], "may replace", 1);
    } else if (strcmp(prog, "find") == 0) {
        for (int i = 1; i < nw; i++)
            if (strcmp(words[i], "-delete") == 0 ||
                (strcmp(words[i], "-exec") == 0 && i + 1 < nw && is_delete_program(words[i + 1]))) {
                c->changes = 1;
                c->unknown = 1;
            }
    }
}

/* Splits a suggested line into its commands and checks each one,
 * plus every "> file" that would overwrite an existing file. */
static void check_changes(const char *line, ChangeCheck *c)
{
    char *tokens[MAX_TOKENS];
    char *words[MAX_ARGS];
    int wq[MAX_ARGS], nw = 0;

    memset(c, 0, sizeof(*c));
    int ntok = tokenize(line, tokens);

    for (int i = 0; i <= ntok; i++) {
        char *t = i < ntok ? tokens[i] : NULL;

        if (t == NULL || t == OP_PIPE || is_list_op(t)) {
            check_command(c, words, wq, nw);
            nw = 0;
        } else if (t == OP_OUT) {
            if (i + 1 < ntok) {
                check_target(c, tokens[i + 1], token_quoted[i + 1], "overwrites", 1);
                i++;
            }
        } else if (t == OP_IN || t == OP_APPEND || t == OP_ERR) {
            i++;   /* skip the file name: these don't destroy anything */
        } else if (t != OP_ERR2OUT && nw < MAX_ARGS) {
            wq[nw] = token_quoted[i];
            words[nw++] = t;
        }
    }
}

/* ---------- AI context ---------- */

#define AI_CONTEXT_FILES    40   /* file names sent to the model */
#define AI_CONTEXT_COMMANDS 8    /* recent commands sent to the model */

static int compare_names(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Describes where the user is, so the model can resolve words like
 * "this" or "the file you made" instead of guessing:
 *   - the current folder (getcwd)
 *   - the files in it, folders marked with / (opendir, readdir, stat)
 *   - the last few commands from the history */
static void build_ai_context(char *out, size_t size)
{
    char cwd[PATH_MAX];
    size_t len;

    if (getcwd(cwd, sizeof(cwd)) == NULL)
        strcpy(cwd, "?");
    len = (size_t)snprintf(out, size, "Current folder: %s\nFiles here: ", cwd);

    char *names[256];
    int n = 0, total = 0;
    DIR *d = opendir(".");
    if (d != NULL) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.')
                continue;   /* skip hidden files, . and .. */
            total++;
            if (n < 256) {
                struct stat st;
                int is_dir = stat(e->d_name, &st) == 0 && S_ISDIR(st.st_mode);
                names[n] = malloc(strlen(e->d_name) + 2);
                if (names[n] == NULL)
                    break;
                sprintf(names[n], "%s%s", e->d_name, is_dir ? "/" : "");
                n++;
            }
        }
        closedir(d);
    }
    qsort(names, (size_t)n, sizeof(char *), compare_names);

    if (n == 0 && len < size)
        len += (size_t)snprintf(out + len, size - len, "(none)");
    for (int i = 0; i < n; i++) {
        if (i < AI_CONTEXT_FILES && len < size)
            len += (size_t)snprintf(out + len, size - len, "%s%s", i ? ", " : "", names[i]);
        free(names[i]);
    }
    if (total > AI_CONTEXT_FILES && len < size)
        len += (size_t)snprintf(out + len, size - len, ", and %d more", total - AI_CONTEXT_FILES);
    if (len < size)
        len += (size_t)snprintf(out + len, size - len, "\n");

    /* the newest history entry is the current ai: request itself, so skip it */
    int end = history_count - 1;
    int start = end - AI_CONTEXT_COMMANDS < 0 ? 0 : end - AI_CONTEXT_COMMANDS;
    if (end > start && len < size)
        len += (size_t)snprintf(out + len, size - len, "Recent commands, oldest first:\n");
    for (int i = start; i < end && len < size; i++)
        len += (size_t)snprintf(out + len, size - len, "- %s\n", history[i]);
}

/* Sends the request to Ollama. Returns 0 and fills reply on success. */
static int ai_ask_model(const char *request, char *reply, size_t reply_size)
{
    const char *host = getenv("AISH_HOST");
    const char *model = getenv("AISH_MODEL");
    if (host == NULL || *host == '\0')
        host = AI_DEFAULT_HOST;
    if (model == NULL || *model == '\0')
        model = AI_DEFAULT_MODEL;

    static char body[32768], esc[16384], message[8192];
    char context[6144], url[512];
    size_t len = 0;

    /* Build a chat: system rules, example turns, then the real request.
     * num_ctx and keep_alive keep the model's memory use small:
     * a short context window, and unload after 2 idle minutes. */
    len += (size_t)snprintf(body + len, sizeof(body) - len,
             "{\"model\":\"%s\",\"stream\":false,\"keep_alive\":\"2m\","
             "\"options\":{\"temperature\":0,\"num_ctx\":2048,\"num_predict\":120},"
             "\"messages\":[", model);

    json_escape(AI_SYSTEM, esc, sizeof(esc));
    len += (size_t)snprintf(body + len, sizeof(body) - len,
             "{\"role\":\"system\",\"content\":\"%s\"}", esc);

    for (int i = 0; AI_EXAMPLES[i][0] != NULL; i++) {
        len += (size_t)snprintf(body + len, sizeof(body) - len,
                 ",{\"role\":\"user\",\"content\":\"%s\"}"
                 ",{\"role\":\"assistant\",\"content\":\"%s\"}",
                 AI_EXAMPLES[i][0], AI_EXAMPLES[i][1]);
    }

    /* the real request, with the context in front of it */
    build_ai_context(context, sizeof(context));
    snprintf(message, sizeof(message), "Context:\n%s\nRequest: %s", context, request);
    json_escape(message, esc, sizeof(esc));
    len += (size_t)snprintf(body + len, sizeof(body) - len,
             ",{\"role\":\"user\",\"content\":\"%s\"}]}", esc);

    snprintf(url, sizeof(url), "%s/api/chat", host);

    CURL *curl = curl_easy_init();
    if (curl == NULL) {
        fprintf(stderr, "aish: ai: could not start libcurl\n");
        return -1;
    }

    Buffer resp = { NULL, 0 };
    struct curl_slist *headers = curl_slist_append(NULL, "Content-Type: application/json");

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, on_http_data);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 90L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, on_http_progress);

    printf("Asking %s ...\n", model);
    fflush(stdout);

    got_sigint = 0;
    CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    int result = -1;
    if (rc == CURLE_ABORTED_BY_CALLBACK) {
        printf("Cancelled.\n");
    } else if (rc != CURLE_OK) {
        fprintf(stderr, "aish: ai: cannot reach %s (%s)\n", host, curl_easy_strerror(rc));
        fprintf(stderr, "      Check that Ollama is running on the Mac with OLLAMA_HOST=0.0.0.0\n");
    } else if (status != 200) {
        fprintf(stderr, "aish: ai: server answered HTTP %ld\n", status);
        if (resp.data)
            fprintf(stderr, "      %s\n", resp.data);
    } else if (resp.data == NULL || json_get_string(resp.data, "content", reply, reply_size) < 0) {
        fprintf(stderr, "aish: ai: could not read the model's reply\n");
    } else {
        result = 0;
    }

    free(resp.data);
    return result;
}

/* Handles "ai: <request>": ask, clean, check, confirm, then run. */
static void ai_handle(const char *request)
{
    char raw[2048], cmd[MAX_LINE], answer[32];

    while (isspace((unsigned char)*request))
        request++;
    if (*request == '\0') {
        fprintf(stderr, "usage: ai: <what you want to do>   e.g.  ai: show free disk space\n");
        return;
    }

    if (ai_ask_model(request, raw, sizeof(raw)) < 0)
        return;

    clean_command(raw, cmd, sizeof(cmd));
    if (cmd[0] == '\0') {
        fprintf(stderr, "aish: ai: the model did not return a command, try rephrasing\n");
        return;
    }

    printf("Suggested: %s\n", cmd);

    const char *rule = ai_blocked_rule(cmd);
    if (rule) {
        fprintf(stderr, "aish: blocked by safety check (matches \"%s\")\n", rule);
        return;
    }

    /* a command that deletes, moves or overwrites needs a stronger "yes" */
    ChangeCheck check;
    check_changes(cmd, &check);

    if (check.changes && check.existing == 0 && !check.unknown) {
        printf("Nothing to change: %s not found. Nothing was run.\n",
               check.missing[0] ? check.missing : "the files it names were");
        return;
    }

    if (check.changes) {
        printf("Warning: this permanently changes files:\n%s", check.report);
        if (check.existing > check.shown)
            printf("  ... and %d more\n", check.existing - check.shown);
        if (check.unknown)
            printf("  and any files that find matches\n");
        if (check.missing[0])
            printf("  (not found, so not affected: %s)\n", check.missing);
        printf("Type yes to run it: ");
    } else {
        printf("Run it? [y/N] ");
    }
    fflush(stdout);

    got_sigint = 0;
    if (fgets(answer, sizeof(answer), stdin) == NULL) {
        clearerr(stdin);
        if (!got_sigint)
            printf("\n");
        printf("Cancelled.\n");
        return;
    }
    answer[strcspn(answer, "\r\n")] = '\0';
    int approved = check.changes ? strcmp(answer, "yes") == 0
                                 : (answer[0] == 'y' || answer[0] == 'Y');
    if (!approved) {
        printf("Cancelled.\n");
        return;
    }

    history_add(cmd);
    execute_line(cmd);
}

/* ---------- main loop ---------- */

int main(void)
{
    char line[MAX_LINE];

    curl_global_init(CURL_GLOBAL_DEFAULT);
    init_shell();
    printf("aish - type 'help' for built-in commands, 'exit' to quit\n");

    while (1) {
        if (got_sigchld) {
            got_sigchld = 0;
            reap_jobs();
        }

        print_prompt();
        got_sigint = 0;

        if (fgets(line, sizeof(line), stdin) == NULL) {
            if (got_sigint || (ferror(stdin) && errno == EINTR)) {
                clearerr(stdin);   /* Ctrl+C at the prompt: show a new prompt */
                continue;
            }
            printf("\n");          /* Ctrl+D (end of input) */
            break;
        }

        /* remove the trailing newline and skip empty lines */
        line[strcspn(line, "\n")] = '\0';
        char *start = line;
        while (isspace((unsigned char)*start))
            start++;
        if (*start == '\0')
            continue;

        history_add(line);

        if (strncmp(start, "ai:", 3) == 0)
            ai_handle(start + 3);   /* AI mode */
        else
            execute_line(line);     /* normal command */
    }

    shell_exit(0);
    return 0;
}
