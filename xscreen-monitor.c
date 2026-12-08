#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <time.h>
#include <sys/select.h>
#include <sys/wait.h>

#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>

#define MAX_OUTPUTS 32

/*
 * Temps de calme (ms) après le dernier événement RandR avant de
 * reconfigurer. Les écrans DisplayPort envoient des rafales
 * d'événements (connexion, EDID, réveil...) et nos propres appels
 * xrandr en génèrent aussi.
 */
#define DEBOUNCE_MS 700

/*
 * Nouvelles tentatives si la configuration n'a pas pu être appliquée
 * (lien DP pas prêt, EDID absent, xrandr en échec...).
 */
#define RETRY_BASE_MS 1000
#define RETRY_MAX_MS  8000
#define RETRY_MAX     10

/*
 * Vérifications forcées (avec sondage matériel) après le démarrage :
 * au boot, un écran DP peut apparaître plusieurs secondes après le
 * lancement du daemon sans qu'aucun événement ne soit émis.
 */
static const long long STARTUP_RECHECKS_MS[] = { 2000, 5000, 10000, 20000 };
#define NUM_STARTUP_RECHECKS \
    ((int)(sizeof(STARTUP_RECHECKS_MS) / sizeof(STARTUP_RECHECKS_MS[0])))

static Display *dpy = NULL;
static Window root;

static int randr_event_base;
static int randr_error_base;

static volatile sig_atomic_t running = 1;

/*
 * Écrans prioritaires.
 *
 * Si l'un de ces noms est trouvé dans l'EDID d'un écran externe,
 * cet écran devient l'unique écran actif.
 */
static const char *PRIMARY_ONLY_MONITORS[] = {
    "Odyssey G93SC",
    NULL
};


/* ============================================================
 * Utilitaires
 * ============================================================ */

static void handle_signal(int sig)
{
    (void)sig;
    running = 0;
}

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void log_msg(const char *fmt, ...)
{
    char stamp[32];
    time_t t = time(NULL);
    struct tm tm;

    localtime_r(&t, &tm);
    strftime(stamp, sizeof(stamp), "%H:%M:%S", &tm);

    printf("[%s] ", stamp);

    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);

    printf("\n");
}


/* ============================================================
 * Exécution de xrandr
 * ============================================================ */

static int run_xrandr(char *const argv[])
{
    printf("[cmd]");
    for (int i = 0; argv[i]; i++)
        printf(" %s", argv[i]);
    printf("\n");

    fflush(stdout);

    pid_t pid = fork();

    if (pid < 0) {
        perror("fork");
        return -1;
    }

    if (pid == 0) {
        execvp("xrandr", argv);

        perror("execvp(xrandr)");
        _exit(127);
    }

    int status;

    while (waitpid(pid, &status, 0) < 0) {
        if (errno == EINTR)
            continue;

        perror("waitpid");
        return -1;
    }

    if (!WIFEXITED(status))
        return -1;

    return WEXITSTATUS(status);
}


/* ============================================================
 * Recherche de l'EDID
 * ============================================================ */

/*
 * Lit la propriété EDID d'une sortie.
 * Retourne le nombre d'octets (0 si absente / pas encore disponible).
 */
static unsigned long read_edid(RROutput output, unsigned char **out)
{
    *out = NULL;

    Atom edid_atom = XInternAtom(dpy, "EDID", True);

    if (edid_atom == None)
        return 0;

    unsigned char *data = NULL;
    unsigned long nitems = 0;
    unsigned long bytes_after = 0;
    int actual_format = 0;
    Atom actual_type = None;

    int status = XRRGetOutputProperty(
        dpy, output, edid_atom,
        0, 256,             /* en unités de 32 bits : jusqu'à 1 Ko */
        False, False, AnyPropertyType,
        &actual_type, &actual_format,
        &nitems, &bytes_after, &data
    );

    if (status != Success || !data || nitems == 0 || actual_format != 8) {
        if (data)
            XFree(data);
        return 0;
    }

    *out = data;
    return nitems;
}

static int edid_contains(
    const unsigned char *edid,
    unsigned long len,
    const char *wanted)
{
    size_t wanted_len = strlen(wanted);

    for (unsigned long i = 0; i + wanted_len <= len; i++) {
        if (memcmp(edid + i, wanted, wanted_len) == 0)
            return 1;
    }

    return 0;
}


/* ============================================================
 * État des sorties
 * ============================================================ */

typedef struct {
    RROutput id;
    char     name[128];

    int      connected;
    int      is_internal;
    int      is_priority;
    int      has_edid;

    /* Mode préféré (celui que choisirait xrandr --auto). */
    RRMode   pref_mode;
    int      pref_w;
    int      pref_h;

    /* État actuel. */
    RRCrtc   crtc;
    RRMode   cur_mode;
    int      cur_x;
    int      cur_y;

    /* État voulu. */
    int      want_on;
    int      want_x;
    int      want_y;
} output_state_t;

typedef struct {
    output_state_t out[MAX_OUTPUTS];
    int            n;
    RROutput       cur_primary;
    RROutput       want_primary;
} screen_state_t;

/*
 * Lit l'état de toutes les sorties.
 *
 * probe = 1 : XRRGetScreenResources, qui force le serveur X à
 *             interroger le matériel (détection DP, relecture EDID).
 * probe = 0 : XRRGetScreenResourcesCurrent, état en cache (rapide).
 */
static int read_state(screen_state_t *st, int probe)
{
    memset(st, 0, sizeof(*st));

    XRRScreenResources *res = probe
        ? XRRGetScreenResources(dpy, root)
        : XRRGetScreenResourcesCurrent(dpy, root);

    if (!res) {
        log_msg("Impossible de récupérer les ressources RandR");
        return -1;
    }

    st->cur_primary = XRRGetOutputPrimary(dpy, root);

    for (int i = 0; i < res->noutput && st->n < MAX_OUTPUTS; i++) {

        XRROutputInfo *info = XRRGetOutputInfo(dpy, res, res->outputs[i]);

        if (!info)
            continue;

        output_state_t *o = &st->out[st->n++];

        o->id = res->outputs[i];
        strncpy(o->name, info->name, sizeof(o->name) - 1);

        o->connected   = (info->connection == RR_Connected);
        o->is_internal = (strncmp(info->name, "eDP", 3) == 0);
        o->crtc        = info->crtc;

        /*
         * Mode préféré : les npreferred premiers modes sont les
         * préférés ; à défaut on prend le premier.
         */
        if (info->nmode > 0) {
            o->pref_mode = info->modes[0];

            for (int m = 0; m < res->nmode; m++) {
                if (res->modes[m].id == o->pref_mode) {
                    o->pref_w = (int)res->modes[m].width;
                    o->pref_h = (int)res->modes[m].height;
                    break;
                }
            }
        }

        if (o->crtc != None) {
            XRRCrtcInfo *ci = XRRGetCrtcInfo(dpy, res, o->crtc);

            if (ci) {
                o->cur_mode = ci->mode;
                o->cur_x    = ci->x;
                o->cur_y    = ci->y;
                XRRFreeCrtcInfo(ci);
            }
        }

        if (o->connected && !o->is_internal) {
            unsigned char *edid = NULL;
            unsigned long len = read_edid(o->id, &edid);

            o->has_edid = (len > 0);

            for (int p = 0; edid && PRIMARY_ONLY_MONITORS[p]; p++) {
                if (edid_contains(edid, len, PRIMARY_ONLY_MONITORS[p])) {
                    o->is_priority = 1;
                    break;
                }
            }

            if (edid)
                XFree(edid);
        }

        XRRFreeOutputInfo(info);
    }

    XRRFreeScreenResources(res);
    return 0;
}


/* ============================================================
 * Calcul de la configuration voulue
 * ============================================================ */

typedef enum {
    PLAN_OK,          /* configuration calculée */
    PLAN_NOT_READY,   /* écran connecté mais pas encore exploitable */
    PLAN_NOTHING      /* rien à faire (pas d'écran interne) */
} plan_result_t;

static plan_result_t plan(screen_state_t *st)
{
    output_state_t *internal = NULL;
    output_state_t *priority = NULL;
    output_state_t *externals[MAX_OUTPUTS];
    int num_externals = 0;
    int not_ready = 0;

    for (int i = 0; i < st->n; i++) {
        output_state_t *o = &st->out[i];

        if (!o->connected)
            continue;

        if (o->pref_mode == None) {
            /*
             * Typique au boot en DP : la sortie est vue connectée
             * mais l'EDID / la liste des modes n'est pas encore lue.
             */
            log_msg("%s connecté mais sans mode (pas encore prêt)", o->name);
            not_ready = 1;
            continue;
        }

        if (o->is_internal) {
            if (!internal)
                internal = o;
            continue;
        }

        if (!o->has_edid)
            log_msg("%s : EDID absent", o->name);

        externals[num_externals++] = o;

        if (o->is_priority && !priority) {
            priority = o;
            log_msg("Moniteur prioritaire : %s", o->name);
        }
    }

    if (!internal) {
        log_msg("Aucun écran interne eDP utilisable");
        return not_ready ? PLAN_NOT_READY : PLAN_NOTHING;
    }

    log_msg("Interne : %s, externes : %d", internal->name, num_externals);

    if (priority) {
        /* Écran prioritaire seul, en 0x0. */
        priority->want_on = 1;
        priority->want_x  = 0;
        priority->want_y  = 0;
        st->want_primary  = priority->id;
    }
    else if (num_externals == 0) {
        internal->want_on = 1;
        internal->want_x  = 0;
        internal->want_y  = 0;
        st->want_primary  = internal->id;
    }
    else {
        /*
         * Externes côte à côte, alignés par le bas,
         * eDP en dessous, aligné à gauche.
         */
        int max_h = 0;

        for (int i = 0; i < num_externals; i++) {
            if (externals[i]->pref_h > max_h)
                max_h = externals[i]->pref_h;
        }

        int x = 0;

        for (int i = 0; i < num_externals; i++) {
            externals[i]->want_on = 1;
            externals[i]->want_x  = x;
            externals[i]->want_y  = max_h - externals[i]->pref_h;
            x += externals[i]->pref_w;
        }

        internal->want_on = 1;
        internal->want_x  = 0;
        internal->want_y  = max_h;
        st->want_primary  = internal->id;
    }

    return not_ready ? PLAN_NOT_READY : PLAN_OK;
}


/* ============================================================
 * Comparaison / application
 * ============================================================ */

static int is_applied(const screen_state_t *want, const screen_state_t *cur)
{
    if (cur->cur_primary != want->want_primary)
        return 0;

    for (int i = 0; i < want->n; i++) {
        const output_state_t *w = &want->out[i];
        const output_state_t *c = NULL;

        for (int j = 0; j < cur->n; j++) {
            if (cur->out[j].id == w->id) {
                c = &cur->out[j];
                break;
            }
        }

        if (!c)
            return 0;

        if (w->want_on) {
            if (c->crtc == None ||
                c->cur_mode != w->pref_mode ||
                c->cur_x != w->want_x ||
                c->cur_y != w->want_y)
                return 0;
        }
        else if (c->crtc != None) {
            return 0;
        }
    }

    return 1;
}

static int apply(const screen_state_t *st)
{
    static char mode_buf[MAX_OUTPUTS][32];
    static char pos_buf[MAX_OUTPUTS][32];

    char *argv[1 + MAX_OUTPUTS * 7 + 1];
    int n = 0;

    argv[n++] = "xrandr";

    for (int i = 0; i < st->n; i++) {
        const output_state_t *o = &st->out[i];

        if (o->want_on) {
            snprintf(mode_buf[i], sizeof(mode_buf[i]), "0x%lx",
                     (unsigned long)o->pref_mode);
            snprintf(pos_buf[i], sizeof(pos_buf[i]), "%dx%d",
                     o->want_x, o->want_y);

            argv[n++] = "--output";
            argv[n++] = (char *)o->name;
            argv[n++] = "--mode";
            argv[n++] = mode_buf[i];
            argv[n++] = "--pos";
            argv[n++] = pos_buf[i];

            if (o->id == st->want_primary)
                argv[n++] = "--primary";
        }
        else if (o->crtc != None || o->connected) {
            /*
             * Inclut les sorties débranchées qui ont gardé un CRTC
             * (zone fantôme dans le framebuffer).
             */
            argv[n++] = "--output";
            argv[n++] = (char *)o->name;
            argv[n++] = "--off";
        }
    }

    argv[n] = NULL;

    return run_xrandr(argv);
}

/*
 * Retourne 0 si la configuration est en place,
 * -1 s'il faut réessayer plus tard.
 */
static int update_configuration(int probe)
{
    screen_state_t st;

    log_msg("Détection des écrans%s", probe ? " (sondage matériel)" : "");

    if (read_state(&st, probe) != 0)
        return -1;

    plan_result_t pr = plan(&st);

    if (pr == PLAN_NOTHING)
        return 0;

    if (is_applied(&st, &st)) {
        log_msg("Configuration déjà en place");
        return pr == PLAN_NOT_READY ? -1 : 0;
    }

    int rc = apply(&st);

    if (rc != 0)
        log_msg("xrandr a échoué (code %d)", rc);

    /* Vérifie que la configuration a réellement été appliquée. */
    XSync(dpy, False);

    screen_state_t after;

    if (read_state(&after, 0) != 0)
        return -1;

    if (!is_applied(&st, &after)) {
        log_msg("Configuration non appliquée, nouvel essai prévu");
        return -1;
    }

    log_msg("Configuration appliquée");

    return pr == PLAN_NOT_READY ? -1 : 0;
}


/* ============================================================
 * Main
 * ============================================================ */

int main(void)
{
    /* Logs visibles même redirigés vers un fichier. */
    setvbuf(stdout, NULL, _IOLBF, 0);

    dpy = XOpenDisplay(NULL);

    if (!dpy) {
        fprintf(stderr, "Impossible d'ouvrir DISPLAY\n");
        return EXIT_FAILURE;
    }

    root = DefaultRootWindow(dpy);

    if (!XRRQueryExtension(dpy, &randr_event_base, &randr_error_base)) {
        fprintf(stderr, "Extension XRandR indisponible\n");
        XCloseDisplay(dpy);
        return EXIT_FAILURE;
    }

    XRRSelectInput(
        dpy,
        root,
        RRScreenChangeNotifyMask |
        RRCrtcChangeNotifyMask |
        RROutputChangeNotifyMask |
        RROutputPropertyNotifyMask
    );

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    int x_fd = ConnectionNumber(dpy);

    long long start      = now_ms();
    long long next_run   = start;   /* configuration initiale immédiate */
    int       need_probe = 1;
    int       retries    = 0;
    int       startup_i  = 0;

    /* Dernier état de connexion connu, pour savoir quand sonder. */
    RROutput  known_out[MAX_OUTPUTS];
    Connection known_conn[MAX_OUTPUTS];
    int       num_known = 0;

    log_msg("Daemon RandR actif");

    while (running) {

        /* ---------------- Événements X ---------------- */

        while (XPending(dpy)) {
            XEvent ev;
            XNextEvent(dpy, &ev);

            if (ev.type == randr_event_base + RRScreenChangeNotify) {
                XRRUpdateConfiguration(&ev);
                next_run = now_ms() + DEBOUNCE_MS;
                retries = 0;
            }
            else if (ev.type == randr_event_base + RRNotify) {
                XRRNotifyEvent *ne = (XRRNotifyEvent *)&ev;

                if (ne->subtype == RRNotify_OutputChange) {
                    XRROutputChangeNotifyEvent *oc =
                        (XRROutputChangeNotifyEvent *)&ev;

                    /*
                     * Sonde uniquement sur un vrai changement de
                     * connexion, pas sur nos propres changements de
                     * mode/position (sinon boucle).
                     */
                    int k;
                    for (k = 0; k < num_known; k++)
                        if (known_out[k] == oc->output)
                            break;

                    if (k == num_known && num_known < MAX_OUTPUTS) {
                        known_out[num_known] = oc->output;
                        known_conn[num_known] = oc->connection;
                        num_known++;
                        need_probe = 1;
                    }
                    else if (k < num_known &&
                             known_conn[k] != oc->connection) {
                        known_conn[k] = oc->connection;
                        need_probe = 1;
                        log_msg("Changement de connexion détecté");
                    }
                }

                next_run = now_ms() + DEBOUNCE_MS;
                retries = 0;
            }
        }

        /* ---------------- Échéances ---------------- */

        long long now = now_ms();

        if (startup_i < NUM_STARTUP_RECHECKS &&
            now >= start + STARTUP_RECHECKS_MS[startup_i]) {

            startup_i++;
            need_probe = 1;

            if (next_run < 0 || next_run > now)
                next_run = now;
        }

        if (next_run >= 0 && now >= next_run) {

            int probe = need_probe;
            need_probe = 0;
            next_run = -1;

            if (update_configuration(probe) != 0) {
                if (retries < RETRY_MAX) {
                    long long delay = RETRY_BASE_MS << retries;

                    if (delay > RETRY_MAX_MS)
                        delay = RETRY_MAX_MS;

                    retries++;
                    need_probe = 1;
                    next_run = now_ms() + delay;

                    log_msg("Nouvel essai %d/%d dans %lld ms",
                            retries, RETRY_MAX, delay);
                }
                else {
                    log_msg("Abandon après %d essais, en attente d'un "
                            "événement", RETRY_MAX);
                    retries = 0;
                }
            }
            else {
                retries = 0;
            }

            /* Les événements générés par xrandr seront traités au
             * prochain tour (et ne déclencheront rien si l'état est
             * déjà le bon). */
            continue;
        }

        /* ---------------- Attente ---------------- */

        long long wake = -1;

        if (next_run >= 0)
            wake = next_run;

        if (startup_i < NUM_STARTUP_RECHECKS) {
            long long s = start + STARTUP_RECHECKS_MS[startup_i];
            if (wake < 0 || s < wake)
                wake = s;
        }

        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(x_fd, &fds);

        struct timeval tv, *tvp = NULL;

        if (wake >= 0) {
            long long d = wake - now_ms();
            if (d < 0)
                d = 0;
            tv.tv_sec  = d / 1000;
            tv.tv_usec = (d % 1000) * 1000;
            tvp = &tv;
        }

        if (select(x_fd + 1, &fds, NULL, NULL, tvp) < 0 && errno != EINTR) {
            perror("select");
            break;
        }
    }

    XCloseDisplay(dpy);

    return EXIT_SUCCESS;
}
