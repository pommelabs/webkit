/*
 * pomme_web.c: the C API in pomme_web.h, over WPE WebKit's GLib API and
 * WPEPlatform's headless display.
 *
 * Everything that touches WebKit runs on one thread, the WebKit thread,
 * which owns GLib's default main context. Public functions copy their
 * arguments into a task and queue it there.
 */
#define _GNU_SOURCE
#include "pomme_web.h"

#include <dlfcn.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include <wpe/headless/wpe-headless.h>
#include <wpe/webkit.h>

#ifndef POMME_WEB_WEBKIT_VERSION
#define POMME_WEB_WEBKIT_VERSION "unknown"
#endif

struct pomme_web_view {
    WebKitWebView *web_view;
    WPEView *wpe_view;
    WebKitUserContentManager *content;
    GHashTable *handlers; /* name -> signal handler id */
    GHashTable *schemes;  /* schemes the view handles, lowercased */
    pomme_web_callback callback;
    void *user_data;
    uint64_t pending_navigation;
    uint64_t navigation;
};

static GThread *webkit_thread;
static GMainContext *webkit_context;
static WPEDisplay *display;
static WebKitWebContext *web_context;
static WebKitNetworkSession *network_session;
static uint64_t next_id = 1;
/* Views not yet freed, so late async results can tell. WebKit thread only. */
static GHashTable *live_views;
/* Schemes registered with the web context, and the requests in them that
 * wait for an answer (id -> WebKitURISchemeRequest). WebKit thread only. */
static GHashTable *context_schemes;
static GHashTable *scheme_requests;

static uint64_t new_id(void)
{
    return __atomic_fetch_add(&next_id, 1, __ATOMIC_RELAXED);
}

uint32_t pomme_web_abi_version(void)
{
    return POMME_WEB_ABI_VERSION;
}

const char *pomme_web_webkit_version(void)
{
    return POMME_WEB_WEBKIT_VERSION;
}

void pomme_web_free_string(char *s)
{
    g_free(s);
}

/* ---- Tasks ------------------------------------------------------------ */

typedef struct {
    void (*run)(void *);
    void *data;
    /* Set for tasks the caller waits for. */
    GMutex *mutex;
    GCond *cond;
    gboolean done;
} task;

static gboolean run_task(gpointer p)
{
    task *t = p;
    t->run(t->data);
    if (t->mutex) {
        g_mutex_lock(t->mutex);
        t->done = TRUE;
        g_cond_signal(t->cond);
        g_mutex_unlock(t->mutex);
    } else {
        g_free(t);
    }
    return G_SOURCE_REMOVE;
}

/* Queues `run(data)` on the WebKit thread. */
static void post(void (*run)(void *), void *data)
{
    task *t = g_new0(task, 1);
    t->run = run;
    t->data = data;
    g_main_context_invoke(webkit_context, run_task, t);
}

/* Runs `run(data)` on the WebKit thread and waits for it. */
static void post_and_wait(void (*run)(void *), void *data)
{
    if (g_thread_self() == webkit_thread) {
        run(data);
        return;
    }
    GMutex mutex;
    GCond cond;
    g_mutex_init(&mutex);
    g_cond_init(&cond);
    task t = {run, data, &mutex, &cond, FALSE};
    g_mutex_lock(&mutex);
    g_main_context_invoke(webkit_context, run_task, &t);
    while (!t.done)
        g_cond_wait(&cond, &mutex);
    g_mutex_unlock(&mutex);
    g_mutex_clear(&mutex);
    g_cond_clear(&cond);
}

/* ---- Start-up --------------------------------------------------------- */

/* The folder this library was loaded from. */
static char *library_dir(void)
{
    Dl_info info;
    if (!dladdr((void *)pomme_web_init, &info) || !info.dli_fname)
        return NULL;
    char resolved[PATH_MAX];
    if (!realpath(info.dli_fname, resolved))
        return NULL;
    return g_path_get_dirname(resolved);
}

/* Points WebKit at the helper processes and modules shipped next to this
 * library, unless the environment already says where they are. */
static void set_up_environment(void)
{
    char *lib = library_dir();
    if (lib) {
        char *libexec = g_build_filename(lib, "..", "libexec", "wpe-webkit-2.0", NULL);
        if (g_file_test(libexec, G_FILE_TEST_IS_DIR))
            g_setenv("WEBKIT_EXEC_PATH", libexec, FALSE);
        g_free(libexec);
        char *gio = g_build_filename(lib, "gio", "modules", NULL);
        if (g_file_test(gio, G_FILE_TEST_IS_DIR))
            g_setenv("GIO_EXTRA_MODULES", gio, FALSE);
        g_free(gio);
        char *bundle = g_build_filename(lib, "wpe-webkit-2.0", "injected-bundle", NULL);
        if (g_file_test(bundle, G_FILE_TEST_IS_DIR))
            g_setenv("WEBKIT_INJECTED_BUNDLE_PATH", bundle, FALSE);
        g_free(bundle);
        g_free(lib);
    }
    /* Most machines pomme runs on, CI runners included, have no GPU that
     * WebKit can share buffers with, so draw with Skia on the CPU into
     * shared memory unless asked otherwise. */
    if (!g_getenv("POMME_WEB_GPU"))
        g_setenv("WEBKIT_SKIA_ENABLE_CPU_RENDERING", "1", FALSE);
}

typedef struct {
    char *data_dir;
    GMutex mutex;
    GCond cond;
    gboolean ready;
    char *error;
} start_args;

static gpointer webkit_main(gpointer p)
{
    start_args *args = p;
    g_main_context_acquire(webkit_context);

    GError *error = NULL;
    display = wpe_display_headless_new();
    if (!wpe_display_connect(display, &error)) {
        args->error = g_strdup_printf("cannot start WPE's headless display: %s",
                                      error ? error->message : "unknown error");
        g_clear_error(&error);
        g_clear_object(&display);
    } else {
        wpe_display_set_primary(display);
        live_views = g_hash_table_new(NULL, NULL);
        context_schemes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        script_replies = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
                                               (GDestroyNotify)webkit_script_message_reply_unref);
        scheme_requests = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free,
                                                g_object_unref);
        web_context = webkit_web_context_new();
        if (args->data_dir) {
            char *data = g_build_filename(args->data_dir, "data", NULL);
            char *cache = g_build_filename(args->data_dir, "cache", NULL);
            network_session = webkit_network_session_new(data, cache);
            g_free(data);
            g_free(cache);
        } else {
            network_session = webkit_network_session_new_ephemeral();
        }
    }

    gboolean ok = display != NULL;
    g_mutex_lock(&args->mutex);
    args->ready = TRUE;
    g_cond_signal(&args->cond);
    g_mutex_unlock(&args->mutex);
    if (!ok)
        return NULL;

    /* WebKit's thread runs until the process exits. */
    for (;;)
        g_main_context_iteration(webkit_context, TRUE);
    return NULL;
}

int pomme_web_init(const char *data_dir, char **error)
{
    static GMutex init_mutex;
    static int result = 1; /* 1: not started yet */
    g_mutex_lock(&init_mutex);
    if (result != 1) {
        g_mutex_unlock(&init_mutex);
        if (result && error)
            *error = g_strdup("WebKit failed to start earlier");
        return result;
    }
    set_up_environment();
    /* WebKit's run loop for its main thread is GLib's default context. */
    webkit_context = g_main_context_default();

    start_args args = {0};
    args.data_dir = data_dir ? g_strdup(data_dir) : NULL;
    g_mutex_init(&args.mutex);
    g_cond_init(&args.cond);
    g_mutex_lock(&args.mutex);
    webkit_thread = g_thread_new("pomme-webkit", webkit_main, &args);
    while (!args.ready)
        g_cond_wait(&args.cond, &args.mutex);
    g_mutex_unlock(&args.mutex);
    g_mutex_clear(&args.mutex);
    g_cond_clear(&args.cond);
    g_free(args.data_dir);

    if (args.error) {
        result = -1;
        if (error)
            *error = args.error;
        else
            g_free(args.error);
    } else {
        result = 0;
    }
    g_mutex_unlock(&init_mutex);
    return result;
}

/* ---- Events ----------------------------------------------------------- */

static void emit(pomme_web_view *view, pomme_web_event *event)
{
    if (view->callback)
        view->callback(view->user_data, event);
}

static void emit_state(pomme_web_view *view)
{
    WebKitWebView *wv = view->web_view;
    pomme_web_event e = {0};
    e.kind = POMME_WEB_EVENT_STATE;
    e.text = webkit_web_view_get_uri(wv);
    e.title = webkit_web_view_get_title(wv);
    e.number = webkit_web_view_get_estimated_load_progress(wv);
    if (webkit_web_view_is_loading(wv))
        e.flags |= POMME_WEB_STATE_LOADING;
    if (webkit_web_view_can_go_back(wv))
        e.flags |= POMME_WEB_STATE_CAN_GO_BACK;
    if (webkit_web_view_can_go_forward(wv))
        e.flags |= POMME_WEB_STATE_CAN_GO_FORWARD;
    if (e.text && g_str_has_prefix(e.text, "https:"))
        e.flags |= POMME_WEB_STATE_SECURE;
    emit(view, &e);
}

static void on_notify(GObject *object, GParamSpec *pspec, gpointer p)
{
    (void)object;
    (void)pspec;
    emit_state(p);
}

static void on_load_changed(WebKitWebView *wv, WebKitLoadEvent load_event, gpointer p)
{
    pomme_web_view *view = p;
    pomme_web_event e = {0};
    e.kind = POMME_WEB_EVENT_NAVIGATION;
    switch (load_event) {
    case WEBKIT_LOAD_STARTED:
        view->navigation = view->pending_navigation ? view->pending_navigation : new_id();
        view->pending_navigation = 0;
        e.phase = POMME_WEB_NAVIGATION_STARTED;
        break;
    case WEBKIT_LOAD_REDIRECTED:
        e.phase = POMME_WEB_NAVIGATION_REDIRECTED;
        break;
    case WEBKIT_LOAD_COMMITTED:
        e.phase = POMME_WEB_NAVIGATION_COMMITTED;
        break;
    case WEBKIT_LOAD_FINISHED:
        e.phase = POMME_WEB_NAVIGATION_FINISHED;
        break;
    }
    e.id = view->navigation;
    e.text = webkit_web_view_get_uri(wv);
    emit(view, &e);
    emit_state(view);
}

static gboolean on_load_failed(WebKitWebView *wv, WebKitLoadEvent load_event,
                               const char *uri, GError *error, gpointer p)
{
    (void)wv;
    (void)load_event;
    pomme_web_view *view = p;
    pomme_web_event e = {0};
    e.kind = POMME_WEB_EVENT_NAVIGATION;
    e.phase = POMME_WEB_NAVIGATION_FAILED;
    e.id = view->navigation;
    e.text = uri;
    e.error_code = error ? error->code : -1;
    e.error_domain = error ? g_quark_to_string(error->domain) : NULL;
    e.title = error ? error->message : "load failed";
    emit(view, &e);
    /* Returning TRUE stops WebKit from showing its own error page; an
     * iOS web view shows none either. */
    return TRUE;
}

static void on_process_terminated(WebKitWebView *wv, WebKitWebProcessTerminationReason reason,
                                  gpointer p)
{
    (void)wv;
    pomme_web_event e = {0};
    e.kind = POMME_WEB_EVENT_PROCESS_TERMINATED;
    e.error_code = (int32_t)reason;
    emit(p, &e);
}

static void on_buffer_rendered(WPEView *wpe_view, WPEBuffer *buffer, gpointer p)
{
    (void)wpe_view;
    pomme_web_view *view = p;
    GError *error = NULL;
    GBytes *bytes = wpe_buffer_import_to_pixels(buffer, &error);
    if (!bytes) {
        g_warning("pomme-web: cannot read a frame's pixels: %s", error ? error->message : "?");
        g_clear_error(&error);
        return;
    }
    gsize size = 0;
    const uint8_t *pixels = g_bytes_get_data(bytes, &size);
    pomme_web_event e = {0};
    e.kind = POMME_WEB_EVENT_FRAME;
    e.width = (uint32_t)wpe_buffer_get_width(buffer);
    e.height = (uint32_t)wpe_buffer_get_height(buffer);
    e.stride = e.width * 4;
    if (size < (gsize)e.stride * e.height)
        return;
    e.pixels = pixels;
    emit(view, &e);
}

static void on_script_message(WebKitUserContentManager *content, JSCValue *value, gpointer p)
{
    (void)content;
    struct {
        pomme_web_view *view;
        char *name;
    } *h = p;
    char *json = value ? jsc_value_to_json(value, 0) : NULL;
    pomme_web_event e = {0};
    e.kind = POMME_WEB_EVENT_SCRIPT_MESSAGE;
    e.name = h->name;
    e.text = json ? json : "null";
    emit(h->view, &e);
    g_free(json);
}

/* Replies the page awaits, by id: WebKitScriptMessageReply. */
static GHashTable *script_replies;

static gboolean on_script_message_with_reply(WebKitUserContentManager *content, JSCValue *value,
                                             WebKitScriptMessageReply *reply, gpointer p)
{
    (void)content;
    struct {
        pomme_web_view *view;
        char *name;
    } *h = p;
    uint64_t *key = g_new(uint64_t, 1);
    *key = new_id();
    g_hash_table_insert(script_replies, key, webkit_script_message_reply_ref(reply));
    char *json = value ? jsc_value_to_json(value, 0) : NULL;
    pomme_web_event e = {0};
    e.kind = POMME_WEB_EVENT_SCRIPT_MESSAGE;
    e.id = *key;
    e.name = h->name;
    e.text = json ? json : "null";
    emit(h->view, &e);
    g_free(json);
    return TRUE;
}

/* ---- Views ------------------------------------------------------------ */

typedef struct {
    pomme_web_view *view;
    pomme_web_view_options options;
    char *user_agent;
} new_args;

static void apply_size(pomme_web_view *view, uint32_t width, uint32_t height, double scale)
{
    WPEToplevel *toplevel = wpe_view_get_toplevel(view->wpe_view);
    if (!toplevel)
        return;
    if (scale > 0)
        wpe_toplevel_scale_changed(toplevel, scale);
    if (width && height)
        wpe_toplevel_resize(toplevel, (int)width, (int)height);
}

static void do_new(void *p)
{
    new_args *a = p;
    pomme_web_view *view = a->view;

    WebKitSettings *settings = webkit_settings_new();
    if (a->user_agent)
        webkit_settings_set_user_agent(settings, a->user_agent);
    if (a->options.javascript_disabled)
        webkit_settings_set_enable_javascript_markup(settings, FALSE);
    view->content = webkit_user_content_manager_new();
    view->web_view = g_object_new(WEBKIT_TYPE_WEB_VIEW,
                                  "display", display,
                                  "web-context", web_context,
                                  "network-session", network_session,
                                  "settings", settings,
                                  "user-content-manager", view->content,
                                  NULL);
    g_object_unref(settings);
    g_object_ref_sink(view->web_view);
    view->wpe_view = webkit_web_view_get_wpe_view(view->web_view);

    if (a->options.transparent) {
        WebKitColor clear = {0, 0, 0, 0};
        webkit_web_view_set_background_color(view->web_view, &clear);
    }
    apply_size(view, a->options.width, a->options.height, a->options.scale);

    g_signal_connect(view->web_view, "load-changed", G_CALLBACK(on_load_changed), view);
    g_signal_connect(view->web_view, "load-failed", G_CALLBACK(on_load_failed), view);
    g_signal_connect(view->web_view, "web-process-terminated",
                     G_CALLBACK(on_process_terminated), view);
    g_signal_connect(view->web_view, "notify::title", G_CALLBACK(on_notify), view);
    g_signal_connect(view->web_view, "notify::uri", G_CALLBACK(on_notify), view);
    g_signal_connect(view->web_view, "notify::estimated-load-progress", G_CALLBACK(on_notify),
                     view);
    g_signal_connect(view->wpe_view, "buffer-rendered", G_CALLBACK(on_buffer_rendered), view);
    g_object_set_data(G_OBJECT(view->web_view), "pomme-web-view", view);
    g_hash_table_add(live_views, view);
}

pomme_web_view *pomme_web_view_new(const pomme_web_view_options *options,
                                   pomme_web_callback callback, void *user_data)
{
    if (!webkit_context || !display || !options)
        return NULL;
    pomme_web_view *view = g_new0(pomme_web_view, 1);
    view->callback = callback;
    view->user_data = user_data;
    view->handlers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    view->schemes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    new_args a = {0};
    a.view = view;
    memcpy(&a.options, options,
           MIN(sizeof(a.options), options->struct_size ? options->struct_size : sizeof(a.options)));
    a.user_agent = options->user_agent ? g_strdup(options->user_agent) : NULL;
    a.options.user_agent = NULL;
    post_and_wait(do_new, &a);
    g_free(a.user_agent);
    return view;
}

static void do_free(void *p)
{
    pomme_web_view *view = p;
    view->callback = NULL;
    g_hash_table_remove(live_views, view);
    g_signal_handlers_disconnect_by_data(view->web_view, view);
    g_signal_handlers_disconnect_by_data(view->wpe_view, view);
    GHashTableIter it;
    gpointer name, id;
    g_hash_table_iter_init(&it, view->handlers);
    while (g_hash_table_iter_next(&it, &name, &id)) {
        g_signal_handler_disconnect(view->content, (gulong)(uintptr_t)id);
        webkit_user_content_manager_unregister_script_message_handler(view->content, name, NULL);
    }
    g_hash_table_destroy(view->handlers);
    g_hash_table_destroy(view->schemes);
    g_object_set_data(G_OBJECT(view->web_view), "pomme-web-view", NULL);
    g_object_unref(view->web_view);
    g_object_unref(view->content);
}

void pomme_web_view_free(pomme_web_view *view)
{
    if (!view)
        return;
    post_and_wait(do_free, view);
    g_free(view);
}

typedef struct {
    pomme_web_view *view;
    uint64_t id;
    uint32_t width, height;
    double scale, x, y;
    int flag1, flag2;
    char *s1, *s2, *s3, *s4;
    GBytes *bytes;
} call;

static call *new_call(pomme_web_view *view)
{
    call *c = g_new0(call, 1);
    c->view = view;
    return c;
}

static void free_call(call *c)
{
    g_free(c->s1);
    g_free(c->s2);
    g_free(c->s3);
    g_free(c->s4);
    if (c->bytes)
        g_bytes_unref(c->bytes);
    g_free(c);
}

#define CALL(name, ...)                                                                           \
    static void name(void *p)                                                                      \
    {                                                                                              \
        call *c = p;                                                                               \
        pomme_web_view *view = c->view;                                                            \
        (void)view;                                                                                \
        __VA_ARGS__;                                                                               \
        free_call(c);                                                                              \
    }

CALL(do_set_size, apply_size(view, c->width, c->height, c->scale))

void pomme_web_view_set_size(pomme_web_view *view, uint32_t width, uint32_t height, double scale)
{
    call *c = new_call(view);
    c->width = width;
    c->height = height;
    c->scale = scale;
    post(do_set_size, c);
}

CALL(do_load_uri, {
    view->pending_navigation = c->id;
    webkit_web_view_load_uri(view->web_view, c->s1);
})

uint64_t pomme_web_view_load_uri(pomme_web_view *view, const char *uri)
{
    call *c = new_call(view);
    c->id = new_id();
    c->s1 = g_strdup(uri ? uri : "about:blank");
    uint64_t id = c->id;
    post(do_load_uri, c);
    return id;
}

CALL(do_load_html, {
    view->pending_navigation = c->id;
    webkit_web_view_load_html(view->web_view, c->s1, c->s2);
})

uint64_t pomme_web_view_load_html(pomme_web_view *view, const char *html, const char *base_uri)
{
    call *c = new_call(view);
    c->id = new_id();
    c->s1 = g_strdup(html ? html : "");
    c->s2 = g_strdup(base_uri);
    uint64_t id = c->id;
    post(do_load_html, c);
    return id;
}

CALL(do_load_data, {
    view->pending_navigation = c->id;
    webkit_web_view_load_bytes(view->web_view, c->bytes, c->s1, c->s2, c->s3);
})

uint64_t pomme_web_view_load_data(pomme_web_view *view, const void *data, size_t length,
                                  const char *mime_type, const char *encoding,
                                  const char *base_uri)
{
    call *c = new_call(view);
    c->id = new_id();
    c->bytes = g_bytes_new(data, length);
    c->s1 = g_strdup(mime_type);
    c->s2 = g_strdup(encoding);
    c->s3 = g_strdup(base_uri);
    uint64_t id = c->id;
    post(do_load_data, c);
    return id;
}

CALL(do_reload, {
    view->pending_navigation = c->id;
    webkit_web_view_reload(view->web_view);
})
CALL(do_go_back, {
    view->pending_navigation = c->id;
    webkit_web_view_go_back(view->web_view);
})
CALL(do_go_forward, {
    view->pending_navigation = c->id;
    webkit_web_view_go_forward(view->web_view);
})
CALL(do_stop, webkit_web_view_stop_loading(view->web_view))

static uint64_t post_navigation(pomme_web_view *view, void (*run)(void *))
{
    call *c = new_call(view);
    c->id = new_id();
    uint64_t id = c->id;
    post(run, c);
    return id;
}

uint64_t pomme_web_view_reload(pomme_web_view *view)
{
    return post_navigation(view, do_reload);
}

uint64_t pomme_web_view_go_back(pomme_web_view *view)
{
    return post_navigation(view, do_go_back);
}

uint64_t pomme_web_view_go_forward(pomme_web_view *view)
{
    return post_navigation(view, do_go_forward);
}

void pomme_web_view_stop(pomme_web_view *view)
{
    post(do_stop, new_call(view));
}

typedef struct {
    pomme_web_view *view;
    uint64_t id;
} script_request;

static void on_script_done(GObject *object, GAsyncResult *result, gpointer p)
{
    script_request *r = p;
    GError *error = NULL;
    JSCValue *value = webkit_web_view_evaluate_javascript_finish(WEBKIT_WEB_VIEW(object), result,
                                                                 &error);
    pomme_web_event e = {0};
    e.kind = POMME_WEB_EVENT_SCRIPT_RESULT;
    e.id = r->id;
    char *json = NULL;
    if (value) {
        if (!jsc_value_is_undefined(value))
            json = jsc_value_to_json(value, 0);
        e.text = json;
        g_object_unref(value);
    } else {
        e.error_code = error ? (error->code ? error->code : 1) : 1;
        e.error_domain = error ? g_quark_to_string(error->domain) : NULL;
        e.title = error ? error->message : "script failed";
    }
    /* The view may have been freed while the script ran. */
    if (g_hash_table_contains(live_views, r->view))
        emit(r->view, &e);
    g_free(json);
    g_clear_error(&error);
    g_free(r);
}

CALL(do_evaluate, {
    script_request *r = g_new0(script_request, 1);
    r->view = view;
    r->id = c->id;
    webkit_web_view_evaluate_javascript(view->web_view, c->s1, -1, c->s2, NULL, NULL,
                                        on_script_done, r);
})

uint64_t pomme_web_view_evaluate_js(pomme_web_view *view, const char *script, const char *world)
{
    call *c = new_call(view);
    c->id = new_id();
    c->s1 = g_strdup(script ? script : "");
    c->s2 = g_strdup(world);
    uint64_t id = c->id;
    post(do_evaluate, c);
    return id;
}

static void on_async_script_done(GObject *object, GAsyncResult *result, gpointer p)
{
    script_request *r = p;
    GError *error = NULL;
    JSCValue *value = webkit_web_view_call_async_javascript_function_finish(
        WEBKIT_WEB_VIEW(object), result, &error);
    pomme_web_event e = {0};
    e.kind = POMME_WEB_EVENT_SCRIPT_RESULT;
    e.id = r->id;
    char *json = NULL;
    if (value) {
        if (!jsc_value_is_undefined(value))
            json = jsc_value_to_json(value, 0);
        e.text = json;
        g_object_unref(value);
    } else {
        e.error_code = error ? (error->code ? error->code : 1) : 1;
        e.error_domain = error ? g_quark_to_string(error->domain) : NULL;
        e.title = error ? error->message : "script failed";
    }
    if (g_hash_table_contains(live_views, r->view))
        emit(r->view, &e);
    g_free(json);
    g_clear_error(&error);
    g_free(r);
}

/* WebKit runs the body as an async function and waits for the promise it
 * returns, as WKWebView's callAsyncJavaScript does. */
CALL(do_call_async, {
    script_request *r = g_new0(script_request, 1);
    r->view = view;
    r->id = c->id;
    webkit_web_view_call_async_javascript_function(view->web_view, c->s1, -1, NULL, c->s2, NULL,
                                                   NULL, on_async_script_done, r);
})

uint64_t pomme_web_view_call_async_js(pomme_web_view *view, const char *body, const char *world)
{
    call *c = new_call(view);
    c->id = new_id();
    c->s1 = g_strdup(body ? body : "");
    c->s2 = g_strdup(world);
    uint64_t id = c->id;
    post(do_call_async, c);
    return id;
}

CALL(do_add_user_script, {
    WebKitUserScript *script = webkit_user_script_new(
        c->s1,
        c->flag2 ? WEBKIT_USER_CONTENT_INJECT_TOP_FRAME : WEBKIT_USER_CONTENT_INJECT_ALL_FRAMES,
        c->flag1 ? WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_END
                 : WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START,
        NULL, NULL);
    webkit_user_content_manager_add_script(view->content, script);
    webkit_user_script_unref(script);
})

void pomme_web_view_add_user_script(pomme_web_view *view, const char *source,
                                    int at_document_end, int main_frame_only)
{
    call *c = new_call(view);
    c->s1 = g_strdup(source ? source : "");
    c->flag1 = at_document_end;
    c->flag2 = main_frame_only;
    post(do_add_user_script, c);
}

CALL(do_remove_user_scripts, webkit_user_content_manager_remove_all_scripts(view->content))

void pomme_web_view_remove_all_user_scripts(pomme_web_view *view)
{
    post(do_remove_user_scripts, new_call(view));
}

typedef struct {
    pomme_web_view *view;
    char *name;
} handler;

static void free_handler(gpointer p, GClosure *closure)
{
    (void)closure;
    handler *h = p;
    g_free(h->name);
    g_free(h);
}

CALL(do_add_handler, {
    if (!g_hash_table_contains(view->handlers, c->s1)) {
        if (c->flag1)
            webkit_user_content_manager_register_script_message_handler_with_reply(view->content,
                                                                                   c->s1, NULL);
        else
            webkit_user_content_manager_register_script_message_handler(view->content, c->s1,
                                                                        NULL);
        handler *h = g_new0(handler, 1);
        h->view = view;
        h->name = g_strdup(c->s1);
        char *signal = g_strdup_printf(c->flag1 ? "script-message-with-reply-received::%s"
                                                : "script-message-received::%s",
                                       c->s1);
        GCallback cb = c->flag1 ? G_CALLBACK(on_script_message_with_reply)
                                : G_CALLBACK(on_script_message);
        gulong id = g_signal_connect_data(view->content, signal, cb, h, free_handler, 0);
        g_free(signal);
        g_hash_table_insert(view->handlers, g_strdup(c->s1), (gpointer)(uintptr_t)id);
    }
})

void pomme_web_view_add_message_handler(pomme_web_view *view, const char *name)
{
    if (!name)
        return;
    call *c = new_call(view);
    c->s1 = g_strdup(name);
    post(do_add_handler, c);
}

void pomme_web_view_add_message_handler_with_reply(pomme_web_view *view, const char *name)
{
    if (!name)
        return;
    call *c = new_call(view);
    c->s1 = g_strdup(name);
    c->flag1 = 1;
    post(do_add_handler, c);
}

typedef struct {
    uint64_t id;
    char *json, *error;
} script_reply;

static void do_script_reply(void *p)
{
    script_reply *r = p;
    WebKitScriptMessageReply *reply = g_hash_table_lookup(script_replies, &r->id);
    if (reply) {
        if (r->error) {
            webkit_script_message_reply_return_error_message(reply, r->error);
        } else {
            /* The value is serialized into the page, so any context will do. */
            static JSCContext *context;
            if (!context)
                context = jsc_context_new();
            JSCValue *value = r->json ? jsc_value_new_from_json(context, r->json)
                                      : jsc_value_new_undefined(context);
            webkit_script_message_reply_return_value(reply, value);
            g_object_unref(value);
        }
        g_hash_table_remove(script_replies, &r->id);
    }
    g_free(r->json);
    g_free(r->error);
    g_free(r);
}

void pomme_web_script_message_reply(uint64_t id, const char *json, const char *error)
{
    script_reply *r = g_new0(script_reply, 1);
    r->id = id;
    r->json = g_strdup(json);
    r->error = g_strdup(error);
    post(do_script_reply, r);
}

CALL(do_remove_handler, {
    gpointer id;
    if (g_hash_table_lookup_extended(view->handlers, c->s1, NULL, &id)) {
        g_signal_handler_disconnect(view->content, (gulong)(uintptr_t)id);
        webkit_user_content_manager_unregister_script_message_handler(view->content, c->s1, NULL);
        g_hash_table_remove(view->handlers, c->s1);
    }
})

void pomme_web_view_remove_message_handler(pomme_web_view *view, const char *name)
{
    if (!name)
        return;
    call *c = new_call(view);
    c->s1 = g_strdup(name);
    post(do_remove_handler, c);
}

/* ---- App-provided URL schemes ------------------------------------------ */

/* Schemes WebKit loads itself; an iOS web view won't hand these to an app
 * either (+[WKWebView handlesURLScheme:]). */
static gboolean webkit_scheme(const char *scheme)
{
    static const char *const own[] = {"http", "https", "file", "data", "about", "blob",
                                      "javascript", "ws", "wss", "ftp", "webkit", "resource",
                                      NULL};
    for (int i = 0; own[i]; i++)
        if (!strcmp(scheme, own[i]))
            return TRUE;
    return FALSE;
}

static gboolean valid_scheme(const char *scheme)
{
    if (!g_ascii_isalpha(scheme[0]))
        return FALSE;
    for (const char *c = scheme; *c; c++)
        if (!g_ascii_isalnum(*c) && *c != '+' && *c != '-' && *c != '.')
            return FALSE;
    return TRUE;
}

static void fail_request(WebKitURISchemeRequest *request, GQuark domain, int code,
                         const char *message)
{
    GError *error = g_error_new_literal(domain, code, message);
    webkit_uri_scheme_request_finish_error(request, error);
    g_error_free(error);
}

static void append_header(const char *name, const char *value, gpointer p)
{
    g_string_append_printf(p, "%s: %s\n", name, value);
}

static void on_scheme_request(WebKitURISchemeRequest *request, gpointer p)
{
    (void)p;
    WebKitWebView *wv = webkit_uri_scheme_request_get_web_view(request);
    pomme_web_view *view = wv ? g_object_get_data(G_OBJECT(wv), "pomme-web-view") : NULL;
    const char *scheme = webkit_uri_scheme_request_get_scheme(request);
    if (!view || !view->callback || !g_hash_table_contains(view->schemes, scheme)) {
        /* Another view's scheme: this one loads it as it would any scheme
         * it doesn't know. */
        fail_request(request, WEBKIT_NETWORK_ERROR, WEBKIT_NETWORK_ERROR_UNKNOWN_PROTOCOL,
                     "unsupported URL");
        return;
    }
    uint64_t *key = g_new(uint64_t, 1);
    *key = new_id();
    g_hash_table_insert(scheme_requests, key, g_object_ref(request));

    GString *headers = g_string_new(NULL);
    SoupMessageHeaders *h = webkit_uri_scheme_request_get_http_headers(request);
    if (h)
        soup_message_headers_foreach(h, append_header, headers);
    pomme_web_event e = {0};
    e.kind = POMME_WEB_EVENT_SCHEME_REQUEST;
    e.id = *key;
    e.text = webkit_uri_scheme_request_get_uri(request);
    e.name = webkit_uri_scheme_request_get_http_method(request);
    if (!e.name)
        e.name = "GET";
    e.title = headers->str;
    emit(view, &e);
    g_string_free(headers, TRUE);
}

typedef struct {
    pomme_web_view *view;
    char *scheme;
    int result;
} scheme_args;

static void do_register_scheme(void *p)
{
    scheme_args *a = p;
    if (!g_hash_table_contains(context_schemes, a->scheme)) {
        webkit_web_context_register_uri_scheme(web_context, a->scheme, on_scheme_request, NULL,
                                               NULL);
        /* As on iOS, where a scheme handler's pages may use fetch and are
         * secure contexts. */
        WebKitSecurityManager *security = webkit_web_context_get_security_manager(web_context);
        webkit_security_manager_register_uri_scheme_as_secure(security, a->scheme);
        webkit_security_manager_register_uri_scheme_as_cors_enabled(security, a->scheme);
        g_hash_table_add(context_schemes, g_strdup(a->scheme));
    }
    g_hash_table_add(a->view->schemes, g_strdup(a->scheme));
    a->result = 0;
}

int pomme_web_view_register_scheme(pomme_web_view *view, const char *scheme)
{
    if (!view || !scheme || !*scheme)
        return -1;
    char *lower = g_ascii_strdown(scheme, -1);
    if (!valid_scheme(lower) || webkit_scheme(lower)) {
        g_free(lower);
        return -1;
    }
    scheme_args a = {view, lower, -1};
    post_and_wait(do_register_scheme, &a);
    g_free(lower);
    return a.result;
}

typedef struct {
    uint64_t id;
    int status;
    int32_t code;
    gboolean fail;
    char *mime_type, *headers, *domain, *message;
    GBytes *bytes;
} answer;

static void do_answer(void *p)
{
    answer *a = p;
    WebKitURISchemeRequest *request = g_hash_table_lookup(scheme_requests, &a->id);
    if (request) {
        if (a->fail) {
            GQuark domain = a->domain ? g_quark_from_string(a->domain)
                                      : g_quark_from_static_string("pomme-web");
            fail_request(request, domain, a->code,
                         a->message ? a->message : "the app failed the request");
        } else {
            GInputStream *stream = g_memory_input_stream_new_from_bytes(a->bytes);
            WebKitURISchemeResponse *response =
                webkit_uri_scheme_response_new(stream, (gint64)g_bytes_get_size(a->bytes));
            webkit_uri_scheme_response_set_status(response, a->status ? a->status : 200, NULL);
            if (a->mime_type)
                webkit_uri_scheme_response_set_content_type(response, a->mime_type);
            if (a->headers && *a->headers) {
                SoupMessageHeaders *h = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
                char **lines = g_strsplit(a->headers, "\n", -1);
                for (char **l = lines; *l; l++) {
                    char *colon = strchr(*l, ':');
                    if (!colon || colon == *l)
                        continue;
                    *colon = 0;
                    soup_message_headers_append(h, g_strstrip(*l), g_strstrip(colon + 1));
                }
                g_strfreev(lines);
                /* WebKit takes the MIME type from the headers once there are
                 * any, so they need the content type too. */
                if (a->mime_type && !soup_message_headers_get_one(h, "Content-Type"))
                    soup_message_headers_replace(h, "Content-Type", a->mime_type);
                /* The response takes over the headers. */
                webkit_uri_scheme_response_set_http_headers(response, h);
            }
            webkit_uri_scheme_request_finish_with_response(request, response);
            g_object_unref(response);
            g_object_unref(stream);
        }
        g_hash_table_remove(scheme_requests, &a->id);
    }
    g_free(a->mime_type);
    g_free(a->headers);
    g_free(a->domain);
    g_free(a->message);
    if (a->bytes)
        g_bytes_unref(a->bytes);
    g_free(a);
}

void pomme_web_scheme_request_finish(uint64_t id, int status, const char *mime_type,
                                     const char *headers, const void *data, size_t length)
{
    answer *a = g_new0(answer, 1);
    a->id = id;
    a->status = status;
    a->mime_type = g_strdup(mime_type);
    a->headers = g_strdup(headers);
    a->bytes = g_bytes_new(data, length);
    post(do_answer, a);
}

void pomme_web_scheme_request_fail(uint64_t id, int32_t code, const char *domain,
                                   const char *message)
{
    answer *a = g_new0(answer, 1);
    a->id = id;
    a->fail = TRUE;
    a->code = code;
    a->domain = g_strdup(domain);
    a->message = g_strdup(message);
    post(do_answer, a);
}

/* ---- Input ------------------------------------------------------------ */

static guint32 event_time(void)
{
    return (guint32)(g_get_monotonic_time() / 1000);
}

static void send_event(pomme_web_view *view, WPEEvent *event)
{
    wpe_view_event(view->wpe_view, event);
    wpe_event_unref(event);
}

CALL(do_touch, {
    static const WPEEventType types[] = {WPE_EVENT_TOUCH_DOWN, WPE_EVENT_TOUCH_MOVE,
                                         WPE_EVENT_TOUCH_UP, WPE_EVENT_TOUCH_CANCEL};
    send_event(view, wpe_event_touch_new(types[c->flag1], view->wpe_view,
                                         WPE_INPUT_SOURCE_TOUCHSCREEN, event_time(), 0,
                                         (guint32)c->flag2, c->x, c->y));
})

void pomme_web_view_touch(pomme_web_view *view, pomme_web_touch_phase phase, uint32_t touch_id,
                          double x, double y)
{
    if ((unsigned)phase > POMME_WEB_TOUCH_CANCEL)
        return;
    call *c = new_call(view);
    c->flag1 = (int)phase;
    c->flag2 = (int)touch_id;
    c->x = x;
    c->y = y;
    post(do_touch, c);
}

typedef struct {
    pomme_web_view *view;
    double x, y, dx, dy;
} scroll_args;

static void do_scroll(void *p)
{
    scroll_args *a = p;
    send_event(a->view, wpe_event_scroll_new(a->view->wpe_view, WPE_INPUT_SOURCE_TOUCHPAD,
                                             event_time(), 0, a->dx, a->dy, TRUE, FALSE, a->x,
                                             a->y));
    g_free(a);
}

void pomme_web_view_scroll(pomme_web_view *view, double x, double y, double delta_x,
                           double delta_y)
{
    scroll_args *a = g_new0(scroll_args, 1);
    *a = (scroll_args){view, x, y, delta_x, delta_y};
    post(do_scroll, a);
}

CALL(do_key, {
    send_event(view, wpe_event_keyboard_new(c->flag2 ? WPE_EVENT_KEYBOARD_KEY_DOWN
                                                     : WPE_EVENT_KEYBOARD_KEY_UP,
                                            view->wpe_view, WPE_INPUT_SOURCE_KEYBOARD,
                                            event_time(), 0, 0, (guint)c->flag1));
})

void pomme_web_view_key(pomme_web_view *view, uint32_t keyval, int pressed)
{
    call *c = new_call(view);
    c->flag1 = (int)keyval;
    c->flag2 = pressed;
    post(do_key, c);
}

CALL(do_insert_text, webkit_web_view_execute_editing_command_with_argument(
                         view->web_view, "InsertText", c->s1))

void pomme_web_view_insert_text(pomme_web_view *view, const char *text)
{
    if (!text)
        return;
    call *c = new_call(view);
    c->s1 = g_strdup(text);
    post(do_insert_text, c);
}
