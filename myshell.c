/*
 * Práctica 1 de Sistemas Operativos: MiniShell
 * Autores: Alejandro Cuntin Bariteau y Adrián Hernando Muñoz
 *
 * Intérprete de mandatos POSIX con soporte para tuberías de longitud
 * arbitraria, redirecciones (<, >, >&), ejecución en segundo plano (&),
 * mandatos internos (cd, exit, umask, jobs, fg) y gestión de SIGINT.
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#include "parser.h"

/* Representa una línea completa en ejecución (uno o varios procesos en pipe). */
typedef struct job {
    int id;              /* Identificador visible en jobs (0 si es foreground). */
    pid_t pgid;          /* Grupo de procesos común a toda la tubería. */
    pid_t last_pid;      /* PID del último proceso de la tubería. */
    pid_t *pids;         /* Array dinámico con los PID de cada hijo. */
    int count;           /* Número total de procesos lanzados en el trabajo. */
    int remaining;       /* Procesos que aún no han terminado. */
    char *text;          /* Copia de la línea original para jobs y fg. */
    struct job *next;    /* Siguiente trabajo en la lista enlazada. */
} job;

static job *jobs = NULL;
static int next_job_id = 1;
static int interactive = 0;
static pid_t shell_pgid;
static volatile sig_atomic_t interrupted = 0;

/*
 * Manejador de SIGINT para el propio minishell.
 * Evita que Ctrl-C cierre el intérprete y fuerza un salto de línea
 * usando write() por ser segura dentro de un manejador de señales.
 */
static void on_sigint(int signum)
{
    ssize_t written;

    (void)signum;
    interrupted = 1;
    written = write(STDOUT_FILENO, "\n", 1);
    (void)written;
}

/* Instala un manejador para la señal indicada sin reiniciar llamadas bloqueantes. */
static void set_signal(int number, void (*handler)(int))
{
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    action.sa_handler = handler;
    sigemptyset(&action.sa_mask);
    if (sigaction(number, &action, NULL) == -1) {
        perror("sigaction");
        exit(EXIT_FAILURE);
    }
}

/* Libera toda la memoria dinámica asociada a un trabajo. */
static void free_job(job *item)
{
    free(item->pids);
    free(item->text);
    free(item);
}

/* Desenlaza un trabajo de la lista global y libera su memoria. */
static void remove_job(job *item)
{
    job **cursor;

    cursor = &jobs;
    while (*cursor != NULL && *cursor != item)
        cursor = &(*cursor)->next;
    if (*cursor != NULL)
        *cursor = item->next;
    free_job(item);
}

/* Marca como finalizado un PID concreto dentro de la lista de trabajos. */
static void mark_finished(pid_t pid)
{
    job *item;
    int i;

    for (item = jobs; item != NULL; item = item->next) {
        for (i = 0; i < item->count; i++) {
            if (item->pids[i] == pid) {
                item->pids[i] = 0;
                item->remaining--;
                return;
            }
        }
    }
}

/*
 * Recoge sin bloquear (WNOHANG) todos los hijos que hayan terminado para
 * evitar procesos zombis y elimina de la lista los trabajos ya completados.
 */
static void reap_jobs(void)
{
    pid_t pid;
    int status;
    job *item;
    job *next;

    while ((pid = waitpid(-1, &status, WNOHANG)) > 0)
        mark_finished(pid);
    for (item = jobs; item != NULL; item = next) {
        next = item->next;
        if (item->remaining == 0)
            remove_job(item);
    }
}

/* Abre un fichero y redirige hacia él el descriptor estándar indicado. */
static void redirect_fd(const char *path, int target, int flags)
{
    int fd;

    if (path == NULL)
        return;
    fd = open(path, flags, 0666);
    if (fd == -1) {
        fprintf(stderr, "%s: Error. %s\n", path, strerror(errno));
        _exit(EXIT_FAILURE);
    }
    if (dup2(fd, target) == -1) {
        perror("dup2");
        _exit(EXIT_FAILURE);
    }
    close(fd);
}

/*
 * Código que ejecuta cada proceso hijo de una tubería:
 * configura su grupo de procesos, restaura las señales por defecto,
 * enlaza los descriptores de las tuberías y redirecciones, y llama a execv().
 */
static void child_command(tline *line, int index, int input_fd,
                          int output_fd, int close_fd, pid_t pgid)
{
    /* Coloca al hijo en el grupo del trabajo para aislar SIGINT. */
    if (setpgid(0, pgid) == -1 && errno != EACCES) {
        perror("setpgid");
        _exit(EXIT_FAILURE);
    }
    set_signal(SIGINT, SIG_DFL);
    set_signal(SIGQUIT, SIG_DFL);
    set_signal(SIGTTOU, SIG_DFL);

    /* Conecta los extremos de tubería con entrada/salida estándar. */
    if (input_fd != STDIN_FILENO && dup2(input_fd, STDIN_FILENO) == -1) {
        perror("dup2");
        _exit(EXIT_FAILURE);
    }
    if (output_fd != STDOUT_FILENO && dup2(output_fd, STDOUT_FILENO) == -1) {
        perror("dup2");
        _exit(EXIT_FAILURE);
    }

    /* Cierra todos los descriptores auxiliares para no bloquear EOF. */
    if (input_fd != STDIN_FILENO)
        close(input_fd);
    if (output_fd != STDOUT_FILENO)
        close(output_fd);
    if (close_fd >= 0)
        close(close_fd);

    /* Aplica redirecciones de fichero solo en los extremos de la tubería. */
    if (index == 0)
        redirect_fd(line->redirect_input, STDIN_FILENO, O_RDONLY);
    if (index == line->ncommands - 1) {
        redirect_fd(line->redirect_output, STDOUT_FILENO,
                    O_WRONLY | O_CREAT | O_TRUNC);
        redirect_fd(line->redirect_error, STDERR_FILENO,
                    O_WRONLY | O_CREAT | O_TRUNC);
    }

    if (line->commands[index].filename == NULL) {
        fprintf(stderr, "%s: No se encuentra el mandato\n",
                line->commands[index].argv[0]);
        _exit(127);
    }
    execv(line->commands[index].filename, line->commands[index].argv);
    fprintf(stderr, "%s: Error. %s\n", line->commands[index].argv[0],
            strerror(errno));
    _exit(127);
}

/*
 * Cede el control de la terminal al grupo en primer plano, espera a que
 * terminen todos sus procesos y devuelve el control de la terminal al minishell.
 */
static void wait_for_job(job *item)
{
    pid_t pid;
    int status;
    int signaled;

    signaled = 0;
    if (interactive && tcsetpgrp(STDIN_FILENO, item->pgid) == -1)
        perror("tcsetpgrp");
    while (item->remaining > 0) {
        pid = waitpid(-item->pgid, &status, 0);
        if (pid > 0) {
            if (WIFSIGNALED(status) && WTERMSIG(status) == SIGINT)
                signaled = 1;
            mark_finished(pid);
        } else if (pid == -1 && errno == EINTR) {
            continue;
        } else if (pid == -1 && errno == ECHILD) {
            break;
        } else {
            perror("waitpid");
            break;
        }
    }
    if (interactive && tcsetpgrp(STDIN_FILENO, shell_pgid) == -1)
        perror("tcsetpgrp");
    if (interactive && signaled) {
        putchar('\n');
        fflush(stdout);
    }
}

/*
 * Lanza en paralelo todos los mandatos de la línea comunicados por tuberías.
 * Si termina en '&', registra el trabajo en segundo plano y muestra su PID;
 * en caso contrario, espera a que concluya toda la tubería.
 */
static void run_pipeline(tline *line, const char *text)
{
    job *item;
    job **tail;
    int i;
    int complete;
    int previous;
    int pipe_fd[2];
    pid_t pid;

    item = calloc(1, sizeof(*item));
    if (item == NULL) {
        perror("calloc");
        return;
    }
    item->pids = calloc((size_t)line->ncommands, sizeof(*item->pids));
    item->text = strdup(text);
    if (item->pids == NULL || item->text == NULL) {
        perror("memoria");
        free_job(item);
        return;
    }
    item->count = line->ncommands;
    previous = STDIN_FILENO;

    /* Crea las tuberías necesarias y lanza cada hijo de izquierda a derecha. */
    for (i = 0; i < line->ncommands; i++) {
        pipe_fd[0] = -1;
        pipe_fd[1] = -1;
        if (i + 1 < line->ncommands && pipe(pipe_fd) == -1) {
            perror("pipe");
            break;
        }
        pid = fork();
        if (pid == -1) {
            perror("fork");
            if (pipe_fd[0] >= 0)
                close(pipe_fd[0]);
            if (pipe_fd[1] >= 0)
                close(pipe_fd[1]);
            break;
        }
        if (pid == 0)
            child_command(line, i, previous,
                          pipe_fd[1] >= 0 ? pipe_fd[1] : STDOUT_FILENO,
                          pipe_fd[0], item->pgid);

        /* El primer hijo define el grupo de procesos (pgid) del trabajo. */
        if (item->pgid == 0)
            item->pgid = pid;
        if (setpgid(pid, item->pgid) == -1 && errno != EACCES && errno != ESRCH)
            perror("setpgid");

        item->pids[i] = pid;
        item->last_pid = pid;
        item->remaining++;

        /* El padre cierra los extremos que ya no necesita y guarda el de lectura. */
        if (previous != STDIN_FILENO)
            close(previous);
        if (pipe_fd[1] >= 0)
            close(pipe_fd[1]);
        previous = pipe_fd[0] >= 0 ? pipe_fd[0] : STDIN_FILENO;
    }

    if (previous != STDIN_FILENO)
        close(previous);
    if (item->remaining == 0) {
        free_job(item);
        return;
    }

    complete = (i == line->ncommands);
    if (!complete) {
        /* Si falló pipe() o fork() a mitad, se detienen los hijos ya creados. */
        for (i = 0; i < item->count; i++) {
            if (item->pids[i] > 0)
                kill(item->pids[i], SIGTERM);
        }
    }

    if (line->background && complete) {
        item->id = next_job_id++;
        tail = &jobs;
        while (*tail != NULL)
            tail = &(*tail)->next;
        *tail = item;
        printf("[%d]\n", (int)item->last_pid);
        fflush(stdout);
    } else {
        /* Se inserta temporalmente en la lista para rastrear todos sus PID. */
        item->next = jobs;
        jobs = item;
        wait_for_job(item);
        remove_job(item);
    }
}

/*
 * Mandato interno cd: cambia el directorio de trabajo del minishell
 * (a HOME si no recibe argumentos) y muestra la nueva ruta absoluta.
 */
static void builtin_cd(tcommand *command)
{
    const char *path;
    char *cwd;

    if (command->argc > 2) {
        fprintf(stderr, "cd: demasiados argumentos\n");
        return;
    }
    path = command->argc == 2 ? command->argv[1] : getenv("HOME");
    if (path == NULL) {
        fprintf(stderr, "cd: HOME no está definida\n");
        return;
    }
    if (chdir(path) == -1) {
        fprintf(stderr, "cd: %s\n", strerror(errno));
        return;
    }
    cwd = getcwd(NULL, 0);
    if (cwd == NULL)
        perror("getcwd");
    else {
        printf("%s\n", cwd);
        free(cwd);
    }
}

/*
 * Mandato interno umask: sin argumentos imprime la máscara actual en octal;
 * con un argumento de la forma 0xxx (dígitos octales) actualiza la máscara.
 */
static void builtin_umask(tcommand *command)
{
    const char *value;
    mode_t mask;
    mode_t old;
    int i;

    if (command->argc > 2) {
        fprintf(stderr, "umask: demasiados argumentos\n");
        return;
    }
    if (command->argc == 2) {
        value = command->argv[1];
        if (strlen(value) != 4 || value[0] != '0') {
            fprintf(stderr, "umask: se espera 0 y tres dígitos octales\n");
            return;
        }
        for (i = 1; i < 4; i++) {
            if (value[i] < '0' || value[i] > '7') {
                fprintf(stderr, "umask: se espera 0 y tres dígitos octales\n");
                return;
            }
        }
        mask = (mode_t)strtoul(value, NULL, 8);
        umask(mask);
        return;
    }
    old = umask(0);
    umask(old);
    printf("%04o\n", (unsigned int)old);
}

/* Mandato interno jobs: limpia trabajos terminados y muestra los activos. */
static void builtin_jobs(void)
{
    job *item;
    int last_id;
    char mark;

    reap_jobs();
    last_id = 0;
    for (item = jobs; item != NULL; item = item->next) {
        if (item->id > last_id)
            last_id = item->id;
    }
    for (item = jobs; item != NULL; item = item->next) {
        if (item->id != 0) {
            mark = (item->id == last_id) ? '+' : ' ';
            printf("[%d]%c   Running\t%s\n", item->id, mark, item->text);
        }
    }
}

/*
 * Mandato interno fg: pasa a primer plano el trabajo indicado por su id,
 * o el último trabajo lanzado en segundo plano si no se indica ninguno.
 */
static void builtin_fg(tcommand *command)
{
    job *item;
    job *chosen;
    char *end;
    long id;

    reap_jobs();
    chosen = NULL;
    if (command->argc > 2) {
        fprintf(stderr, "fg: demasiados argumentos\n");
        return;
    }
    if (command->argc == 2) {
        errno = 0;
        id = strtol(command->argv[1], &end, 10);
        if (errno != 0 || *end != '\0' || id < 1) {
            fprintf(stderr, "fg: identificador inválido\n");
            return;
        }
        for (item = jobs; item != NULL; item = item->next) {
            if (item->id == id)
                chosen = item;
        }
    } else {
        for (item = jobs; item != NULL; item = item->next) {
            if (item->id != 0 && (chosen == NULL || item->id > chosen->id))
                chosen = item;
        }
    }
    if (chosen == NULL) {
        fprintf(stderr, "fg: trabajo no encontrado\n");
        return;
    }
    printf("%s\n", chosen->text);
    fflush(stdout);
    if (kill(-chosen->pgid, SIGCONT) == -1 && errno != ESRCH)
        perror("kill");
    wait_for_job(chosen);
    remove_job(chosen);
}

/*
 * Comprueba si la línea corresponde a un mandato interno y lo ejecuta.
 * Devuelve: 0 si es mandato externo, 1 si ya se atendió, 2 si es exit.
 */
static int run_builtin(tline *line)
{
    tcommand *command;
    const char *name;

    if (line->ncommands != 1 || line->commands[0].argc == 0)
        return 0;
    command = &line->commands[0];
    name = command->argv[0];
    if (strcmp(name, "cd") != 0 && strcmp(name, "exit") != 0 &&
        strcmp(name, "umask") != 0 && strcmp(name, "jobs") != 0 &&
        strcmp(name, "fg") != 0)
        return 0;
    if (line->background || line->redirect_input != NULL ||
        line->redirect_output != NULL || line->redirect_error != NULL) {
        fprintf(stderr, "%s: no admite background ni redirecciones\n", name);
        return 1;
    }
    if (strcmp(name, "cd") == 0)
        builtin_cd(command);
    else if (strcmp(name, "umask") == 0)
        builtin_umask(command);
    else if (strcmp(name, "jobs") == 0)
        builtin_jobs();
    else if (strcmp(name, "fg") == 0)
        builtin_fg(command);
    else if (command->argc != 1)
        fprintf(stderr, "exit: demasiados argumentos\n");
    else
        return 2;
    return 1;
}

/* Bucle principal del intérprete: muestra el prompt, analiza y ejecuta líneas. */
int main(void)
{
    char *input;
    char *text;
    size_t capacity;
    ssize_t length;
    tline *line;
    int result;
    job *item;

    input = NULL;
    capacity = 0;
    interactive = isatty(STDIN_FILENO);
    shell_pgid = getpgrp();

    /* El minishell no muere con Ctrl-C ni se detiene al devolver la terminal. */
    set_signal(SIGINT, on_sigint);
    set_signal(SIGQUIT, SIG_IGN);
    set_signal(SIGTTOU, SIG_IGN);

    for (;;) {
        reap_jobs();
        printf("msh> ");
        fflush(stdout);
        errno = 0;
        length = getline(&input, &capacity, stdin);
        if (length == -1) {
            if (errno == EINTR || interrupted) {
                interrupted = 0;
                clearerr(stdin);
                continue;
            }
            break;
        }
        interrupted = 0;
        text = strdup(input);
        if (text == NULL) {
            perror("strdup");
            break;
        }
        if (length > 0 && text[length - 1] == '\n')
            text[length - 1] = '\0';
        line = tokenize(input);
        if (line != NULL && line->ncommands > 0) {
            result = run_builtin(line);
            if (result == 2) {
                free(text);
                break;
            }
            if (result == 0)
                run_pipeline(line, text);
        }
        free(text);
    }

    /* Liberación de la memoria dinámica gestionada por el minishell. */
    free(input);
    while (jobs != NULL) {
        item = jobs;
        jobs = item->next;
        free_job(item);
    }
    return EXIT_SUCCESS;
}
