/*
 * aish-gui - graphical window for the aish shell
 *
 * A GTK 3 window that runs the aish shell inside a real terminal (VTE),
 * so typing, Ctrl+C, Ctrl+Z and job control work exactly as in a normal
 * terminal. Around it, panels show live system data read from /proc:
 *   - CPU and memory usage, uptime, process count
 *   - the processes aish has started, with their state (running, stopped)
 *   - an "Ask the AI" box that sends "ai: <request>" to the shell
 *   - buttons for common commands and for Ctrl+C / Ctrl+Z
 *   - copy and paste: Ctrl+Shift+C / Ctrl+Shift+V, the Mac Command key
 *     (Cmd+C / Cmd+V inside a UTM virtual machine), a right-click menu
 *     and Copy / Paste buttons
 *
 * Install once: sudo apt install libgtk-3-dev libvte-2.91-dev
 * Build: gcc -Wall -Wextra -o aish-gui aish-gui.c $(pkg-config --cflags --libs gtk+-3.0 vte-2.91)
 * Run:   ./aish-gui      (from the folder that holds the compiled aish)
 */

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <gtk/gtk.h>
#include <vte/vte.h>

/* ---------- widgets and state ---------- */

static GtkWidget *terminal;
static GtkWidget *cpu_bar, *mem_bar;
static GtkWidget *uptime_label, *procs_label, *pid_label, *jobs_label;
static GtkWidget *ai_entry, *ai_error;

static GPid shell_pid = 0;   /* PID of the aish process inside the terminal */

/* ---------- reading /proc ---------- */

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

/* CPU usage since the previous call: 1 - (idle time / total time),
 * from the first line of /proc/stat. */
static double cpu_usage_percent(void)
{
    static unsigned long long prev_total = 0, prev_idle = 0;
    unsigned long long v[8] = { 0 }, total = 0, idle;
    char line[512];

    if (read_first_line("/proc/stat", line, sizeof(line)) < 0)
        return 0;
    if (sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu",
               &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7]) < 4)
        return 0;

    for (int i = 0; i < 8; i++)
        total += v[i];
    idle = v[3] + v[4];   /* idle + iowait */

    double usage = 0;
    if (prev_total != 0 && total > prev_total)
        usage = 100.0 * (1.0 - (double)(idle - prev_idle) / (double)(total - prev_total));
    prev_total = total;
    prev_idle = idle;
    return usage < 0 ? 0 : usage;
}

/* Looks up one "Key: value kB" line in /proc/meminfo. */
static long meminfo_kb(const char *key)
{
    FILE *f = fopen("/proc/meminfo", "r");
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

static const char *state_name(char s)
{
    switch (s) {
    case 'R': return "Running";
    case 'S': return "Sleeping";
    case 'D': return "Waiting";
    case 'T': return "Stopped";
    case 't': return "Stopped";
    case 'Z': return "Zombie";
    default:  return "Other";
    }
}

/* Walks /proc: counts every process, and lists the ones whose parent
 * is the aish shell (the commands and jobs it has started). */
static int scan_processes(GString *children)
{
    DIR *d = opendir("/proc");
    struct dirent *e;
    int total = 0;

    if (d == NULL)
        return -1;

    while ((e = readdir(d)) != NULL) {
        const char *p = e->d_name;
        while (*p && isdigit((unsigned char)*p))
            p++;
        if (*p != '\0' || e->d_name[0] == '\0')
            continue;
        total++;

        if (shell_pid <= 0)
            continue;

        /* /proc/<pid>/stat looks like: 1234 (sleep) S 1200 ... */
        char path[300], buf[512];
        snprintf(path, sizeof(path), "/proc/%s/stat", e->d_name);
        if (read_first_line(path, buf, sizeof(buf)) < 0)
            continue;

        char *lp = strchr(buf, '(');
        char *rp = strrchr(buf, ')');
        char state;
        int ppid;
        if (lp == NULL || rp == NULL || rp < lp ||
            sscanf(rp + 2, "%c %d", &state, &ppid) != 2)
            continue;
        if (ppid != shell_pid)
            continue;

        *rp = '\0';
        g_string_append_printf(children, "%-7s %-9s %.15s\n",
                               e->d_name, state_name(state), lp + 1);
    }
    closedir(d);
    return total;
}

/* ---------- updating the panels (every second) ---------- */

static gboolean update_panels(gpointer data)
{
    (void)data;
    char text[128], buf[128];

    double cpu = cpu_usage_percent();
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(cpu_bar), cpu / 100.0);
    snprintf(text, sizeof(text), "%.0f%%", cpu);
    gtk_progress_bar_set_text(GTK_PROGRESS_BAR(cpu_bar), text);

    long total = meminfo_kb("MemTotal"), avail = meminfo_kb("MemAvailable");
    if (total > 0 && avail >= 0) {
        double used = (double)(total - avail) / (double)total;
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(mem_bar), used);
        snprintf(text, sizeof(text), "%.1f of %.1f GiB (%.0f%%)",
                 (total - avail) / 1048576.0, total / 1048576.0, used * 100);
        gtk_progress_bar_set_text(GTK_PROGRESS_BAR(mem_bar), text);
    }

    double up;
    if (read_first_line("/proc/uptime", buf, sizeof(buf)) == 0 && sscanf(buf, "%lf", &up) == 1) {
        long s = (long)up;
        snprintf(text, sizeof(text), "Uptime: %ldh %ldm", s / 3600, (s % 3600) / 60);
        gtk_label_set_text(GTK_LABEL(uptime_label), text);
    }

    GString *children = g_string_new(NULL);
    int procs = scan_processes(children);
    if (procs >= 0) {
        snprintf(text, sizeof(text), "Processes: %d", procs);
        gtk_label_set_text(GTK_LABEL(procs_label), text);
    }
    if (children->len == 0)
        g_string_assign(children, "None running.\nTry: sleep 40, then Ctrl+Z");
    else
        g_string_prepend(children, "PID     STATE     NAME\n");
    gtk_label_set_text(GTK_LABEL(jobs_label), children->str);
    g_string_free(children, TRUE);

    return G_SOURCE_CONTINUE;
}

/* ---------- sending input to the shell ---------- */

/* Types text into the terminal as if the user had typed it. Control
 * characters go through the terminal driver too: \003 (Ctrl+C) becomes
 * SIGINT and \032 (Ctrl+Z) becomes SIGTSTP for the foreground job. */
static void send_to_shell(const char *text)
{
    vte_terminal_feed_child(VTE_TERMINAL(terminal), text, -1);
    gtk_widget_grab_focus(terminal);
}

/* ---------- copy and paste ---------- */

static void copy_selection(void)
{
    if (vte_terminal_get_has_selection(VTE_TERMINAL(terminal)))
        vte_terminal_copy_clipboard_format(VTE_TERMINAL(terminal), VTE_FORMAT_TEXT);
    gtk_widget_grab_focus(terminal);
}

static void paste_clipboard(void)
{
    vte_terminal_paste_clipboard(VTE_TERMINAL(terminal));
    gtk_widget_grab_focus(terminal);
}

static void select_everything(void)
{
    vte_terminal_select_all(VTE_TERMINAL(terminal));
    gtk_widget_grab_focus(terminal);
}

/* Plain Ctrl+C must still reach the shell as "stop the command", so copy
 * and paste use Ctrl+Shift+C / V as Linux terminals do, or the Command
 * key, which a Mac keyboard sends into the virtual machine as Super. */
static gboolean on_terminal_key(GtkWidget *widget, GdkEventKey *event, gpointer data)
{
    (void)widget;
    (void)data;
    guint mods = event->state & gtk_accelerator_get_default_mod_mask();
    guint key = gdk_keyval_to_lower(event->keyval);

    gboolean ctrl_shift = mods == (GDK_CONTROL_MASK | GDK_SHIFT_MASK);
    gboolean command = (mods & (GDK_SUPER_MASK | GDK_META_MASK)) && !(mods & GDK_CONTROL_MASK);
    if (!ctrl_shift && !command)
        return FALSE;

    if (key == GDK_KEY_c) { copy_selection();    return TRUE; }
    if (key == GDK_KEY_v) { paste_clipboard();   return TRUE; }
    if (key == GDK_KEY_a) { select_everything(); return TRUE; }
    return FALSE;
}

static void on_menu_copy(GtkMenuItem *item, gpointer data)  { (void)item; (void)data; copy_selection(); }
static void on_menu_paste(GtkMenuItem *item, gpointer data) { (void)item; (void)data; paste_clipboard(); }
static void on_menu_all(GtkMenuItem *item, gpointer data)   { (void)item; (void)data; select_everything(); }

/* Right-click menu with Copy, Paste and Select all. */
static gboolean on_terminal_click(GtkWidget *widget, GdkEventButton *event, gpointer data)
{
    (void)widget;
    (void)data;
    if (event->type != GDK_BUTTON_PRESS || event->button != 3)
        return FALSE;

    GtkWidget *menu = gtk_menu_new();
    GtkWidget *copy = gtk_menu_item_new_with_label("Copy");
    GtkWidget *paste = gtk_menu_item_new_with_label("Paste");
    GtkWidget *all = gtk_menu_item_new_with_label("Select all");
    gtk_widget_set_sensitive(copy, vte_terminal_get_has_selection(VTE_TERMINAL(terminal)));
    g_signal_connect(copy, "activate", G_CALLBACK(on_menu_copy), NULL);
    g_signal_connect(paste, "activate", G_CALLBACK(on_menu_paste), NULL);
    g_signal_connect(all, "activate", G_CALLBACK(on_menu_all), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), copy);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), paste);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), all);
    gtk_widget_show_all(menu);
    gtk_menu_popup_at_pointer(GTK_MENU(menu), (GdkEvent *)event);
    return TRUE;
}

static void on_copy_button(GtkButton *button, gpointer data)  { (void)button; (void)data; copy_selection(); }
static void on_paste_button(GtkButton *button, gpointer data) { (void)button; (void)data; paste_clipboard(); }

static void on_command_button(GtkButton *button, gpointer data)
{
    (void)button;
    send_to_shell((const char *)data);
}

static void on_ask(GtkWidget *widget, gpointer data)
{
    (void)widget;
    (void)data;
    const char *request = gtk_entry_get_text(GTK_ENTRY(ai_entry));

    while (*request == ' ')
        request++;
    if (*request == '\0') {
        gtk_label_set_text(GTK_LABEL(ai_error), "Type a request first.");
        return;
    }
    gtk_label_set_text(GTK_LABEL(ai_error), "Answer y or n in the terminal.");

    char *line = g_strdup_printf("ai: %s\r", request);
    send_to_shell(line);
    g_free(line);
    gtk_entry_set_text(GTK_ENTRY(ai_entry), "");
}

/* ---------- shell process ---------- */

static void on_spawned(VteTerminal *term, GPid pid, GError *error, gpointer data)
{
    (void)term;
    (void)data;
    if (error != NULL) {
        g_printerr("aish-gui: could not start aish: %s\n", error->message);
        gtk_main_quit();
        return;
    }
    shell_pid = pid;
    char text[64];
    snprintf(text, sizeof(text), "Shell PID: %d", (int)pid);
    gtk_label_set_text(GTK_LABEL(pid_label), text);
}

/* Typing exit in aish closes the window. */
static void on_child_exited(VteTerminal *term, int status, gpointer data)
{
    (void)term;
    (void)status;
    (void)data;
    gtk_main_quit();
}

/* ---------- building the window ---------- */

static GtkWidget *section_title(const char *title, const char *note)
{
    GtkWidget *label = gtk_label_new(NULL);
    char *markup = note
        ? g_markup_printf_escaped("<b>%s</b>  <span size='small'>%s</span>", title, note)
        : g_markup_printf_escaped("<b>%s</b>", title);
    gtk_label_set_markup(GTK_LABEL(label), markup);
    g_free(markup);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(label), "section-title");
    return label;
}

static GtkWidget *plain_label(const char *css_class)
{
    GtkWidget *label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    if (css_class)
        gtk_style_context_add_class(gtk_widget_get_style_context(label), css_class);
    return label;
}

static GtkWidget *progress_bar(void)
{
    GtkWidget *bar = gtk_progress_bar_new();
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(bar), TRUE);
    return bar;
}

static void add_button(GtkWidget *box, const char *label, const char *text)
{
    GtkWidget *b = gtk_button_new_with_label(label);
    g_signal_connect(b, "clicked", G_CALLBACK(on_command_button), (gpointer)text);
    gtk_box_pack_start(GTK_BOX(box), b, FALSE, FALSE, 0);
}

static void load_css(void)
{
    const char *css =
        ".term-wrap { background-color: #15181F; padding: 12px; }"
        ".side { background-color: #F5F3EE; }"
        ".side label { color: #15181F; }"
        ".section-title { font-size: 12pt; margin-top: 6px; }"
        ".hint { color: #4A5160; font-size: 10pt; }"
        ".mono { font-family: Monospace; font-size: 10pt; color: #15181F; }"
        "progressbar text { color: #15181F; font-size: 10pt; }"
        "progressbar trough { min-height: 14px; background-color: #E2DED5; border: none; }"
        "progressbar progress { min-height: 14px; background-color: #E8692F; border: none; }"
        ".toolbar { background-color: #EAE6DD; }"
        ".toolbar label { color: #15181F; }";

    GtkCssProvider *provider = gtk_css_provider_new();
    gtk_css_provider_load_from_data(provider, css, -1, NULL);
    gtk_style_context_add_provider_for_screen(gdk_screen_get_default(),
        GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);
}

int main(int argc, char **argv)
{
    gtk_init(&argc, &argv);
    load_css();

    /* aish must be compiled in the current folder */
    char *cwd = g_get_current_dir();
    char *aish_path = g_build_filename(cwd, "aish", NULL);
    if (!g_file_test(aish_path, G_FILE_TEST_IS_EXECUTABLE)) {
        g_printerr("aish-gui: %s not found. Compile aish first:\n"
                   "  gcc -Wall -Wextra -o aish aish.c -lcurl\n", aish_path);
        return 1;
    }

    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), "aish - AI-Assisted Linux Shell");
    gtk_window_set_default_size(GTK_WINDOW(window), 1200, 720);
    g_signal_connect(window, "destroy", G_CALLBACK(gtk_main_quit), NULL);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *middle = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_box_pack_start(GTK_BOX(root), middle, TRUE, TRUE, 0);

    /* left: the terminal running aish */
    terminal = vte_terminal_new();
    GdkRGBA fg, bg;
    gdk_rgba_parse(&fg, "#E9E6DF");
    gdk_rgba_parse(&bg, "#15181F");
    vte_terminal_set_colors(VTE_TERMINAL(terminal), &fg, &bg, NULL, 0);
    PangoFontDescription *font = pango_font_description_from_string("Monospace 12");
    vte_terminal_set_font(VTE_TERMINAL(terminal), font);
    pango_font_description_free(font);
    vte_terminal_set_scrollback_lines(VTE_TERMINAL(terminal), 5000);
    gtk_widget_set_hexpand(terminal, TRUE);
    gtk_widget_set_vexpand(terminal, TRUE);
    g_signal_connect(terminal, "child-exited", G_CALLBACK(on_child_exited), NULL);
    g_signal_connect(terminal, "key-press-event", G_CALLBACK(on_terminal_key), NULL);
    g_signal_connect(terminal, "button-press-event", G_CALLBACK(on_terminal_click), NULL);

    GtkWidget *scrollbar = gtk_scrollbar_new(GTK_ORIENTATION_VERTICAL,
        gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(terminal)));
    GtkWidget *term_wrap = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_style_context_add_class(gtk_widget_get_style_context(term_wrap), "term-wrap");
    gtk_box_pack_start(GTK_BOX(term_wrap), terminal, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(middle), term_wrap, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(middle), scrollbar, FALSE, FALSE, 0);

    /* right: live panels */
    GtkWidget *side = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_size_request(side, 330, -1);
    gtk_container_set_border_width(GTK_CONTAINER(side), 16);
    gtk_style_context_add_class(gtk_widget_get_style_context(side), "side");
    gtk_box_pack_start(GTK_BOX(middle), side, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(side), section_title("System", "live from /proc"), FALSE, FALSE, 0);
    GtkWidget *cpu_caption = plain_label("hint");
    gtk_label_set_text(GTK_LABEL(cpu_caption), "CPU");
    gtk_box_pack_start(GTK_BOX(side), cpu_caption, FALSE, FALSE, 0);
    cpu_bar = progress_bar();
    gtk_box_pack_start(GTK_BOX(side), cpu_bar, FALSE, FALSE, 0);
    GtkWidget *mem_caption = plain_label("hint");
    gtk_label_set_text(GTK_LABEL(mem_caption), "Memory");
    gtk_box_pack_start(GTK_BOX(side), mem_caption, FALSE, FALSE, 0);
    mem_bar = progress_bar();
    gtk_box_pack_start(GTK_BOX(side), mem_bar, FALSE, FALSE, 0);
    uptime_label = plain_label(NULL);
    procs_label = plain_label(NULL);
    pid_label = plain_label(NULL);
    gtk_box_pack_start(GTK_BOX(side), uptime_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(side), procs_label, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(side), pid_label, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(side), section_title("Started by aish", "from /proc/[pid]/stat"), FALSE, FALSE, 8);
    jobs_label = plain_label("mono");
    gtk_label_set_yalign(GTK_LABEL(jobs_label), 0);
    gtk_widget_set_size_request(jobs_label, -1, 130);   /* fixed height: the AI box never moves */
    gtk_box_pack_start(GTK_BOX(side), jobs_label, FALSE, FALSE, 0);

    gtk_box_pack_start(GTK_BOX(side), section_title("Ask the AI", NULL), FALSE, FALSE, 8);
    ai_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(ai_entry), "show free disk space");
    g_signal_connect(ai_entry, "activate", G_CALLBACK(on_ask), NULL);
    gtk_box_pack_start(GTK_BOX(side), ai_entry, FALSE, FALSE, 0);
    GtkWidget *ask = gtk_button_new_with_label("Ask");
    g_signal_connect(ask, "clicked", G_CALLBACK(on_ask), NULL);
    gtk_box_pack_start(GTK_BOX(side), ask, FALSE, FALSE, 0);
    ai_error = plain_label("hint");
    gtk_label_set_text(GTK_LABEL(ai_error), "The command runs only after you type y.");
    gtk_label_set_line_wrap(GTK_LABEL(ai_error), TRUE);
    gtk_box_pack_start(GTK_BOX(side), ai_error, FALSE, FALSE, 0);

    /* bottom: quick command buttons */
    GtkWidget *toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(toolbar), 8);
    gtk_style_context_add_class(gtk_widget_get_style_context(toolbar), "toolbar");
    add_button(toolbar, "sysinfo", "sysinfo\r");
    add_button(toolbar, "jobs", "jobs\r");
    add_button(toolbar, "history", "history\r");
    add_button(toolbar, "help", "help\r");
    add_button(toolbar, "Ctrl+C", "\003");
    add_button(toolbar, "Ctrl+Z", "\032");
    add_button(toolbar, "fg", "fg\r");
    add_button(toolbar, "bg", "bg\r");
    add_button(toolbar, "Clear", "clear\r");

    GtkWidget *paste_btn = gtk_button_new_with_label("Paste");
    g_signal_connect(paste_btn, "clicked", G_CALLBACK(on_paste_button), NULL);
    gtk_box_pack_end(GTK_BOX(toolbar), paste_btn, FALSE, FALSE, 0);
    GtkWidget *copy_btn = gtk_button_new_with_label("Copy");
    g_signal_connect(copy_btn, "clicked", G_CALLBACK(on_copy_button), NULL);
    gtk_box_pack_end(GTK_BOX(toolbar), copy_btn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(root), toolbar, FALSE, FALSE, 0);

    gtk_container_add(GTK_CONTAINER(window), root);
    gtk_widget_show_all(window);

    /* start aish inside the terminal, with the same environment */
    char *shell_argv[] = { aish_path, NULL };
    vte_terminal_spawn_async(VTE_TERMINAL(terminal), VTE_PTY_DEFAULT, cwd, shell_argv,
                             NULL, G_SPAWN_DEFAULT, NULL, NULL, NULL, -1, NULL,
                             on_spawned, NULL);

    update_panels(NULL);
    g_timeout_add_seconds(1, update_panels, NULL);
    gtk_widget_grab_focus(terminal);

    gtk_main();

    g_free(aish_path);
    g_free(cwd);
    return 0;
}
