/*
 * Smoke test for libpomme-web: loads a page, checks that it draws, runs a
 * script, receives a script message, and writes the last frame as a PNG.
 *
 *     smoke [out.png]
 *
 * Exits 0 when every check passes.
 */
#include "pomme_web.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;

static struct {
    uint64_t load_id, script_id;
    int finished, failed;
    int frames;
    uint8_t *pixels;
    uint32_t width, height;
    char *title;
    char *script_result;
    char *message;
    uint32_t state_flags;
    char *uri;
    uint64_t scheme_request;
    char *scheme_url, *scheme_method;
    int scheme_requests;
} st;

static void on_event(void *user_data, const pomme_web_event *e)
{
    (void)user_data;
    pthread_mutex_lock(&mutex);
    switch (e->kind) {
    case POMME_WEB_EVENT_FRAME:
        free(st.pixels);
        st.pixels = malloc((size_t)e->width * e->height * 4);
        for (uint32_t y = 0; y < e->height; y++)
            memcpy(st.pixels + (size_t)y * e->width * 4, e->pixels + (size_t)y * e->stride,
                   (size_t)e->width * 4);
        st.width = e->width;
        st.height = e->height;
        st.frames++;
        break;
    case POMME_WEB_EVENT_STATE:
        free(st.title);
        st.title = e->title ? strdup(e->title) : NULL;
        free(st.uri);
        st.uri = e->text ? strdup(e->text) : NULL;
        st.state_flags = e->flags;
        break;
    case POMME_WEB_EVENT_SCHEME_REQUEST:
        free(st.scheme_url);
        free(st.scheme_method);
        st.scheme_url = strdup(e->text ? e->text : "");
        st.scheme_method = strdup(e->name ? e->name : "");
        st.scheme_request = e->id;
        st.scheme_requests++;
        break;
    case POMME_WEB_EVENT_NAVIGATION:
        printf("navigation %llu phase %u %s%s%s\n", (unsigned long long)e->id, e->phase,
               e->text ? e->text : "", e->title ? ": " : "", e->title ? e->title : "");
        if (e->phase == POMME_WEB_NAVIGATION_FINISHED && e->id == st.load_id)
            st.finished = 1;
        if (e->phase == POMME_WEB_NAVIGATION_FAILED)
            st.failed = 1;
        break;
    case POMME_WEB_EVENT_SCRIPT_RESULT:
        if (e->id == st.script_id)
            st.script_result = strdup(e->text ? e->text : e->title ? e->title : "(null)");
        break;
    case POMME_WEB_EVENT_SCRIPT_MESSAGE:
        if (e->id && e->name && !strcmp(e->name, "echo")) {
            /* Doubles the number it is sent. */
            char reply[32];
            snprintf(reply, sizeof reply, "%d", 2 * atoi(e->text ? e->text : "0"));
            pomme_web_script_message_reply(e->id, reply, NULL);
            break;
        }
        st.message = strdup(e->text ? e->text : "");
        break;
    case POMME_WEB_EVENT_PROCESS_TERMINATED:
        printf("web process terminated (%d)\n", e->error_code);
        st.failed = 1;
        break;
    }
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&mutex);
}

/* Waits up to `seconds` for `done()` to hold. Call with the mutex held. */
static int wait_for(int (*done)(void), int seconds)
{
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += seconds;
    while (!done() && !st.failed) {
        if (pthread_cond_timedwait(&cond, &mutex, &deadline))
            break;
    }
    return done();
}

/* The pixel at (x, y), as 0xRRGGBB. */
static uint32_t pixel(uint32_t x, uint32_t y)
{
    const uint8_t *p = st.pixels + ((size_t)y * st.width + x) * 4;
    return (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

static int drew_red(void)
{
    return st.finished && st.pixels && pixel(st.width / 2, st.height * 3 / 4) == 0xff0000;
}

static int has_result(void)
{
    return st.script_result != NULL;
}

static int has_message(void)
{
    return st.message != NULL;
}

static int has_scheme_request(void)
{
    return st.scheme_request != 0;
}

static int has_app_title(void)
{
    return st.finished && st.title && !strcmp(st.title, "app home");
}

static int can_go_back(void)
{
    return st.finished && (st.state_flags & POMME_WEB_STATE_CAN_GO_BACK);
}

static int back_on_app_page(void)
{
    return st.finished && st.uri && !strcmp(st.uri, "pomme-test://app/home") && st.title &&
           !strcmp(st.title, "app home");
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = v >> 24;
    p[1] = v >> 16;
    p[2] = v >> 8;
    p[3] = v;
}

static void chunk(FILE *f, const char *type, const uint8_t *data, uint32_t len)
{
    uint8_t b[8];
    put32(b, len);
    memcpy(b + 4, type, 4);
    fwrite(b, 1, 8, f);
    if (len)
        fwrite(data, 1, len, f);
    uLong crc = crc32(0, (const Bytef *)type, 4);
    crc = crc32(crc, data, len);
    put32(b, (uint32_t)crc);
    fwrite(b, 1, 4, f);
}

/* Writes the frame as an RGBA PNG, undoing premultiplication. */
static int write_png(const char *path)
{
    size_t row = (size_t)st.width * 4 + 1;
    size_t raw_len = row * st.height;
    uint8_t *raw = malloc(raw_len);
    for (uint32_t y = 0; y < st.height; y++) {
        uint8_t *out = raw + y * row;
        *out++ = 0;
        for (uint32_t x = 0; x < st.width; x++) {
            const uint8_t *p = st.pixels + ((size_t)y * st.width + x) * 4;
            uint8_t a = p[3];
            for (int c = 0; c < 3; c++) {
                uint8_t v = p[2 - c];
                *out++ = a ? (uint8_t)((v * 255 + a / 2) / a) : 0;
            }
            *out++ = a;
        }
    }
    uLongf z_len = compressBound(raw_len);
    uint8_t *z = malloc(z_len);
    compress2(z, &z_len, raw, raw_len, 6);
    FILE *f = fopen(path, "wb");
    if (!f)
        return 0;
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    uint8_t ihdr[13] = {0};
    put32(ihdr, st.width);
    put32(ihdr + 4, st.height);
    ihdr[8] = 8;
    ihdr[9] = 6;
    chunk(f, "IHDR", ihdr, 13);
    chunk(f, "IDAT", z, (uint32_t)z_len);
    chunk(f, "IEND", NULL, 0);
    fclose(f);
    free(raw);
    free(z);
    return 1;
}

static const char page[] =
    "<!doctype html><html><head><title>pomme smoke</title>"
    "<meta name=viewport content='width=device-width'>"
    "<style>body{margin:0;font:24px sans-serif}"
    "#top{height:50vh;background:#fff;padding:16px}"
    "#bottom{height:50vh;background:#f00}</style></head><body>"
    "<div id=top>Hello from WebKit</div><div id=bottom></div>"
    "<script>window.webkit.messageHandlers.pomme.postMessage({loaded: true, n: 2})</script>"
    "</body></html>";

int main(int argc, char **argv)
{
    const char *out = argc > 1 ? argv[1] : NULL;
    printf("libpomme-web ABI %u, WebKit %s\n", pomme_web_abi_version(),
           pomme_web_webkit_version());

    char *error = NULL;
    if (pomme_web_init(NULL, &error)) {
        fprintf(stderr, "FAIL: pomme_web_init: %s\n", error);
        return 1;
    }

    pomme_web_view_options options = {sizeof options, 320, 240, 2.0, NULL, 0, 0};
    pomme_web_view *view = pomme_web_view_new(&options, on_event, NULL);
    if (!view) {
        fprintf(stderr, "FAIL: pomme_web_view_new\n");
        return 1;
    }
    pomme_web_view_add_message_handler(view, "pomme");
    pomme_web_view_add_message_handler_with_reply(view, "echo");

    int failures = 0;
    pthread_mutex_lock(&mutex);
    st.load_id = pomme_web_view_load_html(view, page, "https://example.invalid/");

    if (!wait_for(drew_red, 60)) {
        fprintf(stderr, "FAIL: the page did not draw (finished %d, frames %d, %ux%u)\n",
                st.finished, st.frames, st.width, st.height);
        failures++;
    } else {
        printf("ok: drew %ux%u after %d frame(s); top 0x%06x, bottom 0x%06x\n", st.width,
               st.height, st.frames, pixel(4, 4), pixel(st.width / 2, st.height * 3 / 4));
        if (st.width != 640 || st.height != 480) {
            fprintf(stderr, "FAIL: expected 640x480 device pixels\n");
            failures++;
        }
        if (pixel(4, 4) != 0xffffff) {
            fprintf(stderr, "FAIL: expected a white top\n");
            failures++;
        }
    }

    if (!wait_for(has_message, 10)) {
        fprintf(stderr, "FAIL: no script message\n");
        failures++;
    } else {
        printf("ok: script message %s\n", st.message);
        if (!strstr(st.message, "\"loaded\":true"))
            failures++;
    }

    st.script_id = pomme_web_view_evaluate_js(view, "document.title + ' ' + (6 * 7)", NULL);
    if (!wait_for(has_result, 10)) {
        fprintf(stderr, "FAIL: no script result\n");
        failures++;
    } else {
        printf("ok: script result %s\n", st.script_result);
        if (strcmp(st.script_result, "\"pomme smoke 42\"")) {
            fprintf(stderr, "FAIL: expected \"pomme smoke 42\"\n");
            failures++;
        }
    }

    /* An async body's promise is awaited, as callAsyncJavaScript does. */
    free(st.script_result);
    st.script_result = NULL;
    st.script_id = pomme_web_view_call_async_js(
        view, "return await new Promise(r => setTimeout(() => r(document.title.length * 2), 10));",
        NULL);
    if (!wait_for(has_result, 10)) {
        fprintf(stderr, "FAIL: no async script result\n");
        failures++;
    } else {
        printf("ok: async script result %s\n", st.script_result);
        if (strcmp(st.script_result, "22")) {
            fprintf(stderr, "FAIL: expected 22\n");
            failures++;
        }
    }

    /* A handler with a reply: postMessage's promise settles with it. */
    free(st.script_result);
    st.script_result = NULL;
    st.script_id = pomme_web_view_call_async_js(
        view, "return await window.webkit.messageHandlers.echo.postMessage(21);", NULL);
    if (!wait_for(has_result, 10)) {
        fprintf(stderr, "FAIL: no reply from the app\n");
        failures++;
    } else {
        printf("ok: the app replied %s\n", st.script_result);
        if (strcmp(st.script_result, "42")) {
            fprintf(stderr, "FAIL: expected 42\n");
            failures++;
        }
    }
    printf("title: %s\n", st.title ? st.title : "(none)");

    if (out && st.pixels) {
        if (write_png(out))
            printf("wrote %s\n", out);
        else
            failures++;
    }

    /* An app-provided scheme: the request comes to us, our answer loads as
     * the page, and the page stays in the back-forward list. */
    /* Registering waits for WebKit's thread, which may be waiting for the
     * mutex to deliver an event. */
    pthread_mutex_unlock(&mutex);
    int https = pomme_web_view_register_scheme(view, "https");
    int test = pomme_web_view_register_scheme(view, "Pomme-Test");
    pthread_mutex_lock(&mutex);
    if (https != -1) {
        fprintf(stderr, "FAIL: registered https\n");
        failures++;
    }
    if (test) {
        fprintf(stderr, "FAIL: could not register pomme-test\n");
        failures++;
    }
    static const char app_page[] = "<!doctype html><title>app home</title><p>from the app";
    st.finished = 0;
    st.load_id = pomme_web_view_load_uri(view, "pomme-test://app/home");
    if (!wait_for(has_scheme_request, 10)) {
        fprintf(stderr, "FAIL: no scheme request\n");
        failures++;
    } else {
        printf("ok: scheme request %s %s\n", st.scheme_method, st.scheme_url);
        if (strcmp(st.scheme_url, "pomme-test://app/home") || strcmp(st.scheme_method, "GET")) {
            fprintf(stderr, "FAIL: expected GET pomme-test://app/home\n");
            failures++;
        }
        uint64_t id = st.scheme_request;
        st.scheme_request = 0;
        pomme_web_scheme_request_finish(id, 200, "text/html", "X-Pomme: 1\n", app_page,
                                        sizeof app_page - 1);
    }
    if (!wait_for(has_app_title, 10)) {
        fprintf(stderr, "FAIL: the app's page did not load (title %s)\n",
                st.title ? st.title : "(none)");
        failures++;
    } else {
        printf("ok: loaded the app's page\n");
    }
    /* A second page from the app: loads with HTML strings or bytes never
     * join the back-forward list, but these do. */
    static const char next_page[] = "<!doctype html><title>next</title><p>more";
    st.finished = 0;
    st.load_id = pomme_web_view_load_uri(view, "pomme-test://app/next");
    if (wait_for(has_scheme_request, 10)) {
        uint64_t id = st.scheme_request;
        st.scheme_request = 0;
        pomme_web_scheme_request_finish(id, 200, "text/html; charset=utf-8", NULL, next_page,
                                        sizeof next_page - 1);
    }
    if (!wait_for(can_go_back, 10)) {
        fprintf(stderr, "FAIL: can't go back to the app's page (flags %u, %s)\n",
                st.state_flags, st.uri ? st.uri : "(none)");
        failures++;
    } else {
        printf("ok: can go back\n");
        st.finished = 0;
        int before = st.scheme_requests;
        st.load_id = pomme_web_view_go_back(view);
        /* Going back asks the app again, as WKWebView does. */
        if (wait_for(has_scheme_request, 10)) {
            uint64_t id = st.scheme_request;
            st.scheme_request = 0;
            pomme_web_scheme_request_finish(id, 0, "text/html", NULL, app_page,
                                            sizeof app_page - 1);
        }
        if (!wait_for(back_on_app_page, 10)) {
            fprintf(stderr, "FAIL: going back did not show the app's page (%s, %d request(s))\n",
                    st.uri ? st.uri : "(none)", st.scheme_requests - before);
            failures++;
        } else {
            printf("ok: went back to %s\n", st.uri);
        }
    }
    /* A failed answer fails the load. */
    st.finished = 0;
    st.failed = 0;
    pomme_web_view_load_uri(view, "pomme-test://app/missing");
    if (wait_for(has_scheme_request, 10)) {
        uint64_t id = st.scheme_request;
        st.scheme_request = 0;
        pomme_web_scheme_request_fail(id, 404, "test", "not here");
    }
    {
        struct timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += 10;
        while (!st.failed && !pthread_cond_timedwait(&cond, &mutex, &deadline)) {
        }
    }
    if (!st.failed) {
        fprintf(stderr, "FAIL: a failed answer did not fail the load\n");
        failures++;
    } else {
        printf("ok: a failed answer fails the load\n");
        st.failed = 0;
    }

    pthread_mutex_unlock(&mutex);

    pomme_web_view_free(view);
    if (failures) {
        fprintf(stderr, "%d check(s) failed\n", failures);
        return 1;
    }
    printf("all checks passed\n");
    return 0;
}
