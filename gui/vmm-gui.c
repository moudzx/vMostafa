/*
 * vmostafa-gui: the dashboard in a window of its own.
 *
 * It starts "vmostafa dashboard" on any free port, reads the address with the
 * token from it, and shows that page. The page does all the work, so there is
 * nothing here that a browser would not show too. When the window closes, the
 * dashboard ends. VMs go on.
 *
 * vmostafa-gui --check loads the page without showing it, prints its title, and
 * ends. The tests use it.
 */
#include <gtk/gtk.h>
#include <signal.h>
#include <string.h>
#include <sys/prctl.h>
#include <webkit2/webkit2.h>

#define CHECK_SECONDS 20

static GSubprocess   *dashboard;
static GtkWidget     *window;
static WebKitWebView *view;
static char          *origin;            /* "http://127.0.0.1:PORT/" */
static gboolean       check, closing;
static int            result = 1;

static void quit(void)
{
    closing = TRUE;
    if (window)
        gtk_widget_destroy(window);
}

static void show_error(const char *text)
{
    if (closing)
        return;
    if (check) {
        g_printerr("vmostafa-gui: %s\n", text);
    } else {
        GtkWidget *d = gtk_message_dialog_new(GTK_WINDOW(window),
            GTK_DIALOG_MODAL, GTK_MESSAGE_ERROR, GTK_BUTTONS_CLOSE, "%s",
            text);
        gtk_dialog_run(GTK_DIALOG(d));
        gtk_widget_destroy(d);
    }
    quit();
}

/* ---- The page ------------------------------------------------------------ */

/* Only our own page, whatever somebody has written into it. */
static gboolean on_policy(WebKitWebView *v, WebKitPolicyDecision *decision,
                          WebKitPolicyDecisionType type, gpointer data)
{
    (void)v;
    (void)data;
    if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE)
        return FALSE;
    WebKitNavigationAction *action =
        webkit_navigation_policy_decision_get_navigation_action(
            WEBKIT_NAVIGATION_POLICY_DECISION(decision));
    const char *uri = webkit_uri_request_get_uri(
        webkit_navigation_action_get_request(action));
    if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION && origin &&
        uri && g_str_has_prefix(uri, origin))
        return FALSE;
    webkit_policy_decision_ignore(decision);
    return TRUE;
}

static void on_title(WebKitWebView *v, GParamSpec *what, gpointer data)
{
    const char *title = webkit_web_view_get_title(v);
    (void)what;
    (void)data;
    if (!title || !*title)
        return;
    gtk_window_set_title(GTK_WINDOW(window), title);
    /* It is only "vMostafa" until the page has got its first answer. */
    if (check && g_str_has_suffix(title, " - vMostafa")) {
        g_print("%s\n", title);
        result = 0;
        quit();
    }
}

static void on_crash(WebKitWebView *v, WebKitWebProcessTerminationReason why,
                     gpointer data)
{
    (void)why;
    (void)data;
    if (!closing)
        webkit_web_view_reload(v);
}

static gboolean on_too_late(gpointer data)
{
    (void)data;
    show_error("the page does not answer");
    return G_SOURCE_REMOVE;
}

/* ---- The dashboard ------------------------------------------------------- */

static void on_line(GObject *source, GAsyncResult *answer, gpointer data)
{
    GDataInputStream *lines = G_DATA_INPUT_STREAM(source);
    char *line = g_data_input_stream_read_line_finish(lines, answer, NULL,
                                                      NULL);
    if (closing) {
        g_free(line);
        return;
    }
    if (!line) {                         /* it has ended, see on_end */
        return;
    }
    char *address = g_strstrip(line), *hash = strchr(address, '#');
    if (!origin && g_str_has_prefix(address, "http://127.0.0.1:") && hash) {
        origin = g_strndup(address, (gsize)(hash - address));
        webkit_web_view_load_uri(view, address);
    }
    g_free(line);
    g_data_input_stream_read_line_async(lines, G_PRIORITY_DEFAULT, NULL,
                                        on_line, data);
}

static void on_end(GObject *source, GAsyncResult *answer, gpointer data)
{
    (void)data;
    g_subprocess_wait_finish(G_SUBPROCESS(source), answer, NULL);
    show_error("vmostafa dashboard has ended. To see why, run it at the terminal.");
}

/* If this program crashes, the dashboard does not stay behind. */
static void on_start(gpointer data)
{
    (void)data;
    prctl(PR_SET_PDEATHSIG, SIGTERM);
}

/* The one next to this program, or any that is installed. */
static char *find_vmm(void)
{
    char *own = g_file_read_link("/proc/self/exe", NULL);
    char *folder = own ? g_path_get_dirname(own) : g_strdup(".");
    char *path = g_build_filename(folder, "vmostafa", NULL);
    g_free(own);
    g_free(folder);
    if (g_file_test(path, G_FILE_TEST_IS_EXECUTABLE))
        return path;
    g_free(path);
    return g_find_program_in_path("vmostafa");
}

static gboolean start_dashboard(void)
{
    GError *error = NULL;
    char *vmm = find_vmm();
    if (!vmm) {
        show_error("vmostafa is missing. It belongs next to this program.");
        return FALSE;
    }
    GSubprocessLauncher *launcher =
        g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDOUT_PIPE);
    g_subprocess_launcher_set_child_setup(launcher, on_start, NULL, NULL);
    dashboard = g_subprocess_launcher_spawn(launcher, &error, vmm,
                                            "dashboard", "--port", "0", NULL);
    g_object_unref(launcher);
    g_free(vmm);
    if (!dashboard) {
        show_error(error->message);
        g_error_free(error);
        return FALSE;
    }
    GDataInputStream *lines = g_data_input_stream_new(
        g_subprocess_get_stdout_pipe(dashboard));
    g_data_input_stream_read_line_async(lines, G_PRIORITY_DEFAULT, NULL,
                                        on_line, NULL);
    g_object_unref(lines);
    g_subprocess_wait_async(dashboard, NULL, on_end, NULL);
    return TRUE;
}

/* ---- The window ---------------------------------------------------------- */

static void on_destroy(GtkWidget *w, gpointer data)
{
    (void)w;
    (void)data;
    closing = TRUE;
    window = NULL;
    if (dashboard)
        g_subprocess_send_signal(dashboard, SIGTERM);
}

static void on_activate(GtkApplication *app, gpointer data)
{
    (void)data;
    if (window) {                        /* started twice: show the first */
        gtk_window_present(GTK_WINDOW(window));
        return;
    }
    /* Nothing of the page is kept on the disk. */
    WebKitWebContext *context = webkit_web_context_new_ephemeral();
    view = WEBKIT_WEB_VIEW(webkit_web_view_new_with_context(context));
    g_object_unref(context);
    WebKitSettings *settings = webkit_web_view_get_settings(view);
    webkit_settings_set_enable_webgl(settings, FALSE);
    webkit_settings_set_enable_webaudio(settings, FALSE);
    webkit_settings_set_enable_media(settings, FALSE);
    webkit_settings_set_javascript_can_open_windows_automatically(settings,
                                                                  FALSE);
    g_signal_connect(view, "decide-policy", G_CALLBACK(on_policy), NULL);
    g_signal_connect(view, "notify::title", G_CALLBACK(on_title), NULL);
    g_signal_connect(view, "web-process-terminated", G_CALLBACK(on_crash),
                     NULL);

    window = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(window), "vMostafa");
    gtk_window_set_icon_name(GTK_WINDOW(window), "vmm");
    gtk_window_set_default_size(GTK_WINDOW(window), 1180, 820);
    gtk_container_add(GTK_CONTAINER(window), GTK_WIDGET(view));
    g_signal_connect(window, "destroy", G_CALLBACK(on_destroy), NULL);
    if (check)
        g_timeout_add_seconds(CHECK_SECONDS, on_too_late, NULL);
    else
        gtk_widget_show_all(window);
    if (start_dashboard())
        gtk_widget_grab_focus(GTK_WIDGET(view));
}

int main(int argc, char **argv)
{
    check = argc == 2 && strcmp(argv[1], "--check") == 0;
    if (argc > 1 && !check) {
        g_printerr("usage: vmostafa-gui [--check]\n");
        return 2;
    }
    g_set_prgname("vmm");                /* belongs to vmm.desktop */
    g_set_application_name("vMostafa");
    /* With other VMs than usual, it is another program. */
    gboolean alone = check || g_getenv("VMM_HOME");
    GtkApplication *app = gtk_application_new("org.vmm.Gui",
        alone ? G_APPLICATION_NON_UNIQUE : (GApplicationFlags)0);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
    int code = g_application_run(G_APPLICATION(app), 1, argv);
    g_object_unref(app);
    return check ? result : code;
}
