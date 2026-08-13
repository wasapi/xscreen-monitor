#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>

#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>

#define MAX_OUTPUTS 32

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
 * Signaux
 * ============================================================ */

static void handle_signal(int sig)
{
    (void)sig;
    running = 0;
}


/* ============================================================
 * Exécution de xrandr
 * ============================================================ */

static int run_xrandr(char *const argv[])
{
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

    do {
        if (waitpid(pid, &status, 0) < 0) {
            perror("waitpid");
            return -1;
        }
    } while (!WIFEXITED(status) && !WIFSIGNALED(status));

    if (!WIFEXITED(status))
        return -1;

    return WEXITSTATUS(status);
}


/* ============================================================
 * Recherche de l'EDID
 * ============================================================ */

/*
 * Vérifie si le nom demandé apparaît dans l'EDID d'une sortie.
 *
 * Contrairement au script Bash, on ne passe pas par :
 *
 *     xrandr --props | awk | xxd | strings | grep
 *
 * On lit directement la propriété EDID XRandR.
 */
static int output_is_monitor(
    RROutput output,
    const char *wanted_name)
{
    Atom edid_atom;

    edid_atom = XInternAtom(dpy, "EDID", True);

    if (edid_atom == None)
        return 0;

    unsigned char *data = NULL;
    unsigned long nitems = 0;
    unsigned long bytes_after = 0;
    int actual_format = 0;
    Atom actual_type = None;

    int status = XRRGetOutputProperty(
        dpy,
        output,
        edid_atom,
        0,
        100,
        False,
        False,
        AnyPropertyType,
        &actual_type,
        &actual_format,
        &nitems,
        &bytes_after,
        &data
    );

    if (status != Success || !data || nitems == 0) {
        if (data)
            XFree(data);

        return 0;
    }

    /*
     * L'EDID est normalement retourné en format 8 bits.
     */
    int found = 0;

    if (actual_format == 8) {
        /*
         * Recherche brute du nom dans les octets EDID.
         *
         * Les chaînes fabricant/modèle sont stockées en ASCII
         * dans les descripteurs EDID.
         */
        size_t wanted_len = strlen(wanted_name);

        for (unsigned long i = 0;
             i + wanted_len <= nitems;
             i++) {

            if (memcmp(
                    data + i,
                    wanted_name,
                    wanted_len
                ) == 0) {

                found = 1;
                break;
            }
        }
    }

    XFree(data);

    return found;
}


/* ============================================================
 * Configuration classique
 *
 * eDP actif + tous les externes au-dessus
 * ============================================================ */

static void configure_classic(
    const char *internal,
    char externals[][128],
    int num_externals)
{
    /*
     * Maximum :
     *
     * xrandr
     * --output INTERNAL
     * --auto
     * --primary
     *
     * + 4 arguments par écran externe
     */
    char *argv[4 + MAX_OUTPUTS * 4 + 1];

    int n = 0;

    argv[n++] = "xrandr";

    argv[n++] = "--output";
    argv[n++] = (char *)internal;
    argv[n++] = "--auto";
    argv[n++] = "--primary";

    for (int i = 0; i < num_externals; i++) {

        argv[n++] = "--output";
        argv[n++] = externals[i];
        argv[n++] = "--auto";
        argv[n++] = "--above";
        argv[n++] = (char *)internal;
    }

    argv[n] = NULL;

    printf("Configuration classique\n");

    if (run_xrandr(argv) != 0) {
        fprintf(stderr, "xrandr: échec de configuration\n");
    }
}


/* ============================================================
 * Configuration écran prioritaire
 * ============================================================ */

static void configure_priority(
    const char *internal,
    char externals[][128],
    int num_externals,
    int priority_index)
{
    /*
     * xrandr
     * --output INTERNAL
     * --off
     * --output PRIORITY
     * --auto
     * --primary
     *
     * puis tous les autres --off
     */

    char *argv[8 + MAX_OUTPUTS * 3 + 1];

    int n = 0;

    argv[n++] = "xrandr";

    /*
     * Éteint l'écran interne.
     */
    argv[n++] = "--output";
    argv[n++] = (char *)internal;
    argv[n++] = "--off";

    /*
     * Active l'écran prioritaire.
     */
    argv[n++] = "--output";
    argv[n++] = externals[priority_index];
    argv[n++] = "--auto";
    argv[n++] = "--primary";

    /*
     * Éteint les autres écrans externes.
     */
    for (int i = 0; i < num_externals; i++) {

        if (i == priority_index)
            continue;

        argv[n++] = "--output";
        argv[n++] = externals[i];
        argv[n++] = "--off";
    }

    argv[n] = NULL;

    printf(
        "Écran prioritaire détecté : %s\n",
        externals[priority_index]
    );

    if (run_xrandr(argv) != 0) {
        fprintf(stderr, "xrandr: échec de configuration\n");
    }
}


/* ============================================================
 * Configuration écran interne uniquement
 * ============================================================ */

static void configure_internal_only(const char *internal)
{
    char *argv[] = {
        "xrandr",
        "--output",
        (char *)internal,
        "--auto",
        "--primary",
        NULL
    };

    printf("Aucun écran externe\n");

    if (run_xrandr(argv) != 0) {
        fprintf(stderr, "xrandr: échec de configuration\n");
    }
}


/* ============================================================
 * Recherche de l'écran interne + externes
 * ============================================================ */

static void update_configuration(void)
{
    XRRScreenResources *res;

    char internal[128] = {0};

    char externals[MAX_OUTPUTS][128];
    int num_externals = 0;

    int priority_index = -1;

    res = XRRGetScreenResourcesCurrent(dpy, root);

    if (!res) {
        fprintf(stderr, "Impossible de récupérer les ressources RandR\n");
        return;
    }

    /*
     * ---------------------------------------------------------
     * Parcours des sorties
     * ---------------------------------------------------------
     */

    for (int i = 0; i < res->noutput; i++) {

        RROutput output = res->outputs[i];

        XRROutputInfo *out =
            XRRGetOutputInfo(dpy, res, output);

        if (!out)
            continue;

        /*
         * Sortie déconnectée.
         */
        if (out->connection != RR_Connected) {

            XRRFreeOutputInfo(out);
            continue;
        }

        /*
         * Écran interne.
         *
         * Même logique que :
         *
         *     $1 ~ /^eDP/
         */
        if (strncmp(out->name, "eDP", 3) == 0) {

            strncpy(
                internal,
                out->name,
                sizeof(internal) - 1
            );

            XRRFreeOutputInfo(out);
            continue;
        }

        /*
         * Écran externe.
         */
        if (num_externals < MAX_OUTPUTS) {

            strncpy(
                externals[num_externals],
                out->name,
                sizeof(externals[num_externals]) - 1
            );

            /*
             * Recherche des écrans prioritaires.
             */
            for (int p = 0;
                 PRIMARY_ONLY_MONITORS[p] != NULL;
                 p++) {

                if (output_is_monitor(
                        output,
                        PRIMARY_ONLY_MONITORS[p])) {

                    if (priority_index < 0) {
                        priority_index = num_externals;
                    }

                    printf(
                        "Moniteur prioritaire : %s (%s)\n",
                        out->name,
                        PRIMARY_ONLY_MONITORS[p]
                    );

                    break;
                }
            }

            num_externals++;
        }

        XRRFreeOutputInfo(out);
    }

    XRRFreeScreenResources(res);


    /* ========================================================
     * Aucun écran interne
     * ======================================================== */

    if (internal[0] == '\0') {

        printf(
            "Aucun écran interne eDP trouvé\n"
        );

        XFlush(dpy);
        return;
    }


    printf(
        "Interne : %s\n",
        internal
    );

    printf(
        "Externes actifs : %d\n",
        num_externals
    );


    /* ========================================================
     * Aucun écran externe
     * ======================================================== */

    if (num_externals == 0) {

        configure_internal_only(internal);

        XFlush(dpy);
        return;
    }


    /* ========================================================
     * Écran prioritaire trouvé
     * ======================================================== */

    if (priority_index >= 0) {

        configure_priority(
            internal,
            externals,
            num_externals,
            priority_index
        );

        XFlush(dpy);
        return;
    }


    /* ========================================================
     * Configuration classique
     * ======================================================== */

    configure_classic(
        internal,
        externals,
        num_externals
    );

    XFlush(dpy);
}


/* ============================================================
 * Main
 * ============================================================ */

int main(void)
{
    dpy = XOpenDisplay(NULL);

    if (!dpy) {
        fprintf(
            stderr,
            "Impossible d'ouvrir DISPLAY\n"
        );

        return EXIT_FAILURE;
    }

    root = DefaultRootWindow(dpy);


    /* --------------------------------------------------------
     * Vérifie RandR
     * -------------------------------------------------------- */

    if (!XRRQueryExtension(
            dpy,
            &randr_event_base,
            &randr_error_base)) {

        fprintf(
            stderr,
            "Extension XRandR indisponible\n"
        );

        XCloseDisplay(dpy);
        return EXIT_FAILURE;
    }


    /* --------------------------------------------------------
     * Demande les événements RandR
     * -------------------------------------------------------- */

    XRRSelectInput(
        dpy,
        root,
        RRScreenChangeNotifyMask |
        RRCrtcChangeNotifyMask |
        RROutputChangeNotifyMask |
        RROutputPropertyNotifyMask
    );


    /* --------------------------------------------------------
     * Signaux
     * -------------------------------------------------------- */

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);


    /* --------------------------------------------------------
     * Première configuration
     * -------------------------------------------------------- */

    printf("Configuration initiale...\n");

    update_configuration();


    /* --------------------------------------------------------
     * Boucle daemon
     * -------------------------------------------------------- */

    printf("Daemon RandR actif\n");

    while (running) {

        XEvent event;

        XNextEvent(dpy, &event);

        /*
         * Tous les événements RandR passent ici.
         *
         * On refait simplement la détection complète.
         * C'est volontaire : c'est beaucoup plus robuste que
         * d'essayer de déduire uniquement ce qui a changé.
         */
        if (event.type >= randr_event_base) {

            printf(
                "\nChangement RandR détecté\n"
            );

            update_configuration();
        }
    }


    /* --------------------------------------------------------
     * Nettoyage
     * -------------------------------------------------------- */

    XCloseDisplay(dpy);

    return EXIT_SUCCESS;
}
