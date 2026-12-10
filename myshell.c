#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <fcntl.h>

#include "parser.h"



/* Estructura para guardar la informacion de cada trabajo */
//La idea es que cada trabajo es un nodo en una lista enlazada, donde hay un puntero apuntando al siguiente nodo, es decir al siguiente trabajo
typedef struct job {
    //Numero identificador del trabajo en segundo plano, para usarlo con jobs o fg 1, si el trabajo se ejecuta en primer plano se queda en 0
    int id;

    //Id del grupo de procesos del trabajo (Process Group ID).
    //Todos los hijos de una misma tubería se meten en el mismo grupo
    pid_t pgid;

    //EL PID del último proceso creado en la tubería
    pid_t last_pid;

    //Array con los PIDs de todos los procesos hijos que forman el trabajo.
    pid_t *pids;

    //Cantidad total de procesos que tenía la línea
    int count;

    //Cuantos procesos siguen vivos
    int remaining;

    //Copiamos el commando que el usuario a escrito en la terminal
    char *text;

    //Puntero al siguiente trabajo, formando una lista enlazada simple con todos los trabajos activos
    struct job *next;
} job;

//Definimos el primer nodo de la lista enlazada, donde se guardan los trabajos en ejecucion.
static job *jobs = NULL;

//Contador para ir asignando el id a los proximos trabajos en background, cuando la lista queda vacia se reinicia a 1
static int next_job_id = 1;

//Guardamos el resultado de isatty(STDIN_FILENO). 
//El resultado depende de si viene de una terminal es decir 1 o de un script 0
static int interactive = 0;

//Guarda el ID del grupo de procesos de este propio archivo.
static pid_t shell_pgid;

//Lo pone a 1 cuando interrumpimos un proceso es decir cuando hacemos Ctrl + C.
static volatile sig_atomic_t interrupted = 0;

//Cuando un proceso hijo termina lo pone a 1
static volatile sig_atomic_t sigchld_received = 0;

static void reap_jobs(int notify);

/* Manejador de SIGINT: marca la interrupcion y hace un salto de linea */
//SIGINT es la señal que se envía cuando pulsamos Ctrl+C en la terminal´
//Basicamente cancela la línea actual, y salta a una línea nueva y vuelve a mostras msh>

static void on_sigint(int signum)
{
    ssize_t written;

    //Evita que el compilador lance un error por parámetro sin usae
    (void)signum;

    //Sirve para avisar al bucle principal de que getline falló porque se ha interrumpido
    interrupted = 1;

    //Imprime el salto de linea en la salida estándar para que el siguiente prompt msh> aparezca abajo
    written = write(STDOUT_FILENO, "\n", 1);

    //Igual que sigsum, en este caso ignora el valor de retorno de write()
    (void)written;
}

/* Manejador de SIGCHLD: solo activa el aviso para recoger hijos fuera de la senal */
static void on_sigchld(int signum)
{
    (void)signum;
    sigchld_received = 1;
}

/* Instala un manejador de senal usando sigaction */
//Es una función auxiliar para configurar qué debe hacer el proceso cuando recibe la señal
static void set_signal(int number, void (*handler)(int))
{

    /* Recibe por parametro, el numero de la señal que queremos configurar (SIGINT por ejemplo)
    Recibe un puntero a la función que manejará (como on_sigint o on_sigchld) */
    struct sigaction action;

    //Inicializa a 0 la variable local "action" para que no tenga basura en la pila
    memset(&action, 0, sizeof(action));
    
    //Asignamos la función manejadora (o SIG_IGN o SIG_DFL) a la estructura
    action.sa_handler = handler;

    //Inicializamos la máscara de señales adicionales 
    sigemptyset(&action.sa_mask);

    //Verificamos que se ha registrado la nueva acción en el sistema operativo.
    if (sigaction(number, &action, NULL) == -1) {
        //Como tercer parametro de sigaction, es NULL ya que no necesitamos guardar una configuración anterior
        perror("sigaction");
        exit(EXIT_FAILURE);
    }
}

/* Libera la memoria asociada a un trabajo */
//Si queremos eliminar un trabajo tenemos que liberar la memoria de ese trabajo
static void free_job(job *item)
{
    //Liberamos memoria del array de identificadores de procesos 
    free(item->pids);
    //Liberamos tambien el commando que hemos escrito en la shell
    free(item->text);
    //Liberamos al completo todo el struct, es decir el nodo o trabajo de nuestra lista
    free(item);
}

/* Elimina un trabajo de la lista enlazada y libera su memoria */
//Puntero que apunta al trabajo que eliminamos, apunta al siguiente trabajo.
static void remove_job(job *item)
{
    //Recibe el puntero al nodo job que acaba de terminar y queremos borrar

    //Es un puntero a puntero. Apunta al puntero al que esta apuntando a job.
    job **cursor;   // **cursor -> *cursor -> job (trabajo)

    /*Apuntando a la direccion de memoria de la variable jobs
    Ahora *cursor = jobs, es decir el primer nodo de nuestra lista */
    cursor = &jobs;

    //Recorremos toda la lista, mientras cursor no sea el puntero que buscamos item
    while (*cursor != NULL && *cursor != item)
    
        /* Mientras no lleguemos al final de la lista pasamos al siguiente "next",
        Ponemos apuntando a cursor al puntero que apunta al siguiente nodo */
        cursor = &(*cursor)->next;

    //Si encontramos el nodo, entonces ponemos el puntero cursor apuntando a lo mismo que apunta el next del nodo que queremos eliminar
    if (*cursor != NULL)
        *cursor = item->next;

    //Libermaos memoria de todo el trabajo, gracias a la función que hemos hecho
    free_job(item);

    //Si la lista de trabajos se queda vacía entonces se reinicia el contador de trabajos en segundo plano a 1
    if (jobs == NULL)
        next_job_id = 1;
}



/* Busca el PID terminado en la lista de trabajos y actualiza los restantes */
//Sirve para registrar que un proceso hijo concreto acaba de terminar.
static void mark_finished(pid_t pid)
{
    //Recibe el pid del proceso hijo que acaba de terminar (devuelto por waitpid en reap_jobs o en wait_for_job)

    //Puntero para ir recorriendo nodo a nodo la lista enlazada de trabajos
    job *item;

    //Indice para recorrer el array pids de cada trabajo
    int i;

    //Recorremos todos los trabajos activos.
    //Avanza usando los punteros, cada vez que quiere pasar al siguiente usa el puntero next
    for (item = jobs; item != NULL; item = item->next) {

        /* Bucle interno, un trabajo puede ser una tubería con varios procesos.
        Revisamos todas las casillas del array de item->pids de ese trabajo*/
        for (i = 0; i < item->count; i++) {

            //Comprobamos si es el hijo que acaba de terminar
            if (item->pids[i] == pid) {

                //Si lo es entonces borramos el PID poniendolo a 0 para dejar marcado que ese hijo terminó
                item->pids[i] = 0;

                //Y restamos 1 al contador de procesos vivos de ese trabajo
                item->remaining--;
                return;
            }
        }
    }
}

/* Recoge hijos terminados sin bloquear y avisa si acaba un trabajo en background */
static void reap_jobs(int notify)
{

    //Recibe 1 o 0 que indica si queremos imprimir por pantalla el mensaje Done

    //Guardamos el PID de cada hijo terminado que nos va devolviendo waitpid
    pid_t pid;

    //El sistema operativo escribe el estado de salida del hijo, necesario para waitpid
    int status;

    //Puntero para recorrer la lista de trabajos de nuevo.
    job *item;

    //Puntero auxiliar clave para guardar cuál es el siguiente nodo antes de borrar item.
    job *next;

    //Hace un bucle con waitpid para recoger todos los hijos terminados sin bloquear.
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0)

        //Si ha terminado algun proceso hijo entonces llama a:
        mark_finished(pid);

    //Recorre la lista para ver cuales han terminado del todo.
    for (item = jobs; item != NULL; item = next) {

        //Antes de eliminar el trabajo que apunte al siguiente trabajo
        next = item->next;

        //Si no quedan procesos hijos vivos dentro de este trabajo en concreto  "item" entonces notificamos con "Done"
        if (item->remaining == 0) {
            if (notify && item->id != 0) {
                printf("\n[%d]+   Done\t%s\n", item->id, item->text);

                //Lo imprimimos automaticamente por pantalla, lo forzamos.
                fflush(stdout); 
            }

            //Eliminamos el trabajo despues de saber que ha terminado
            remove_job(item);
        }
    }
}

/* Abre un fichero y redirige sobre el descriptor indicado (stdin, stdout o stderr) */
static void redirect_fd(const char *path, int target, int flags)
{

    //puntero path nombre del fichero al que redirigir (viene del parser)
    //flags es el modo de apertura (lectura, escritura)
    /*
        0 -> Entrada Normal (conectado al teclado)
        1 -> Salida Normal (concetado a la pantalla)
        2 -> Salida de errores (por defecto conectado a la pantalla)
    */

    //Guardaremos el numero de descriptor temporal al abrir el archivo
    int fd;

    //Si el camino es nulo entonces sealimos de la función.
    if (path == NULL)
        return;
    
    //Abrimos el fichero, 0666 permisos en base octal (lectura y escritura)
    fd = open(path, flags, 0666);

    //Si no podemos abrirlo
    if (fd == -1) {
        fprintf(stderr, "%s: Error. %s\n", path, strerror(errno));

    //Como estamos dentro de un proceso hijo creado con fork(), _exit() evita vaciar dos veces los buffers de stdio
     _exit(EXIT_FAILURE);
    }

    //copiamos el fichero dentro de target, para que así el commando al fichero funcione
    if (dup2(fd, target) == -1) {
        perror("dup2");
        _exit(EXIT_FAILURE);
    }

    //Como el fichero ya se ha duplicado sobre target, cerramos el descriptor temporal fd
    close(fd);
}

/* Configura senales, tuberias y redirecciones en el hijo y ejecuta el mandato */
//Esta función es todo lo que hace cada proceso hijo recien nacido tras el fork(), justo antes de transformarse en el comando real como (ls, grep, etc) con execv()
static void child_command(tline *line, int index, int input_fd,
                          int output_fd, int close_fd, pid_t pgid,
                          const sigset_t *oldmask)
{

    /*
    tline *line es la estructura del parser con toda la línea analizada (lista de comandos, argumentos y nombres de ficheros de redirección)
    index es la posicion que ocupa el hijo en la tubería (0 si es el primero, 1 el segundo, etc)
    input_fd: de donde debe leer este hijo
    output_fd: Adónde debe escribir el hijo
    close_fd: El extremo de lectura de la tubería recíen creada para el siguiente hijo
    gpid: El ID del grupo de procesos del trabajo (0 si este es el primer hijo de la tubería, o el PID del primer hijo para todos los demás)
    oldmask: máscara original que tenia el padre
    */


    //Restauramos la mascara de señales original, "oldmasK", si falla muestra un error y cierra el hijo
    if (sigprocmask(SIG_SETMASK, oldmask, NULL) == -1) {
        perror("sigprocmask");
        _exit(EXIT_FAILURE);
    }

    //Metemos a este proceso hijo, dentro del grupo de procesos pgid del trabajo
    if (setpgid(0, pgid) == -1 && errno != EACCES) {
        perror("setpgid");
        _exit(EXIT_FAILURE);
    }

    //Devuelve Ctrl + C (SIGINT) , termina el proceso
    set_signal(SIGINT, SIG_DFL);

    //Por si este proceso hijo a su vez crea sus propios subprocesos
    set_signal(SIGCHLD, SIG_DFL);
    set_signal(SIGQUIT, SIG_DFL);
    set_signal(SIGTTOU, SIG_DFL);


    //Si la entrada no es el teclado (STDIN), conectamos input_fd al descriptor 0 (STDIN)
    if (input_fd != STDIN_FILENO && dup2(input_fd, STDIN_FILENO) == -1) {
        perror("dup2");
        _exit(EXIT_FAILURE);
    }
    //Si la salida no es la pantalla (STDOUT), conectamos output_fd al descriptor 1 (STDOUT)
    if (output_fd != STDOUT_FILENO && dup2(output_fd, STDOUT_FILENO) == -1) {
        perror("dup2");
        _exit(EXIT_FAILURE);
    }
    //Cerramos los descriptores originales porque ya han quedado duplicados en 0 y 1
    if (input_fd != STDIN_FILENO)
        close(input_fd);
    if (output_fd != STDOUT_FILENO)
        close(output_fd);
    //Cerramos el extremo de lectura de la tuberia siguiente porque este hijo no lo usa
    if (close_fd >= 0)
        close(close_fd);

    //Solo el primer mandato de la tuberia (index == 0) puede tener redireccion de entrada (<)
    if (index == 0)
        redirect_fd(line->redirect_input, STDIN_FILENO, O_RDONLY);
    //Solo el ultimo mandato puede tener redireccion de salida (>) y de error (>&)
    if (index == line->ncommands - 1) {
        redirect_fd(line->redirect_output, STDOUT_FILENO,
                    O_WRONLY | O_CREAT | O_TRUNC);
        redirect_fd(line->redirect_error, STDERR_FILENO,
                    O_WRONLY | O_CREAT | O_TRUNC);
    }
    //Si filename es NULL, el parser no encontro el programa en el PATH del sistema
    if (line->commands[index].filename == NULL) {
        fprintf(stderr, "%s: No se encuentra el mandato\n",
                line->commands[index].argv[0]);
        _exit(127);
    }
    //Sustituimos la memoria del hijo por el programa real; si funciona, nunca retorna aqui
    execv(line->commands[index].filename, line->commands[index].argv);
    //Si llega aqui es porque execv fallo (ej. sin permisos); mostramos error y salimos con 127
    fprintf(stderr, "%s: Error. %s\n", line->commands[index].argv[0],
            strerror(errno));
    _exit(127);
}

/* Cede la terminal al trabajo en primer plano, espera a sus hijos y la recupera */
static void wait_for_job(job *item)
{
    //PID del hijo que va terminando y su estado de salida
    pid_t pid;
    int status;

    //Si estamos en terminal interactiva, cedemos el control del teclado al grupo del trabajo
    if (interactive && tcsetpgrp(STDIN_FILENO, item->pgid) == -1)
        perror("tcsetpgrp");
    //Esperamos hasta que terminen todos los hijos de este trabajo
    while (item->remaining > 0) {
        //El signo menos (-item->pgid) espera a cualquier proceso perteneciente a ese grupo
        pid = waitpid(-item->pgid, &status, 0);
        //Si termino un hijo, lo marcamos como finalizado (resta 1 a remaining)
        if (pid > 0)
            mark_finished(pid);
        //Si una senal interrumpio waitpid, volvemos a esperar
        else if (pid == -1 && errno == EINTR)
            continue;
        //Si ya no quedan hijos en ese grupo, salimos del bucle
        else if (pid == -1 && errno == ECHILD)
            break;
        else {
            perror("waitpid");
            break;
        }
    }
    //Cuando acaban todos los hijos, devolvemos el control de la terminal al MiniShell
    if (interactive && tcsetpgrp(STDIN_FILENO, shell_pgid) == -1)
        perror("tcsetpgrp");
}

/* Lanza todos los mandatos de una linea conectados por tuberias */
static void run_pipeline(tline *line, const char *text)
{
    //Puntero al nuevo trabajo y puntero doble para insertarlo al final si va en background
    job *item;
    job **tail;
    //Indice de bucle, flag de creacion completa y descriptor de lectura del pipe anterior
    int i;
    int complete;
    int previous;
    //Descriptores de la tuberia actual (pipe_fd[0] lectura, pipe_fd[1] escritura)
    int pipe_fd[2];
    pid_t pid;
    sigset_t mask;
    sigset_t oldmask;

    //Reservamos memoria a cero para el nuevo trabajo
    item = calloc(1, sizeof(*item));
    if (item == NULL) {
        perror("calloc");
        return;
    }
    //Reservamos el array de PIDs de los hijos y copiamos el texto del comando
    item->pids = calloc((size_t)line->ncommands, sizeof(*item->pids));
    item->text = strdup(text);
    if (item->pids == NULL || item->text == NULL) {
        perror("memoria");
        free_job(item);
        return;
    }
    //Bloqueamos SIGCHLD mientras creamos los hijos y metemos el trabajo en la lista
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &mask, &oldmask) == -1) {
        perror("sigprocmask");
        free_job(item);
        return;
    }
    //Guardamos el total de mandatos; el primero leera de STDIN (0)
    item->count = line->ncommands;
    previous = STDIN_FILENO;
    //Recorremos todos los mandatos de la linea para lanzarlos de forma concurrente
    for (i = 0; i < line->ncommands; i++) {
        pipe_fd[0] = -1;
        pipe_fd[1] = -1;
        //Si hay un mandato siguiente, creamos la tuberia que los conectara
        if (i + 1 < line->ncommands && pipe(pipe_fd) == -1) {
            perror("pipe");
            break;
        }
        //Creamos el proceso hijo para este mandato
        pid = fork();
        if (pid == -1) {
            perror("fork");
            if (pipe_fd[0] >= 0)
                close(pipe_fd[0]);
            if (pipe_fd[1] >= 0)
                close(pipe_fd[1]);
            break;
        }
        //El hijo configura sus descriptores/senales y ejecuta el mandato con execv
        if (pid == 0)
            child_command(line, i, previous,
                          pipe_fd[1] >= 0 ? pipe_fd[1] : STDOUT_FILENO,
                          pipe_fd[0], item->pgid, &oldmask);
        //El primer hijo creado define el grupo de procesos (pgid) de toda la linea
        if (item->pgid == 0)
            item->pgid = pid;
        //El padre tambien asigna el grupo para evitar condiciones de carrera con el hijo
        if (setpgid(pid, item->pgid) == -1 && errno != EACCES && errno != ESRCH)
            perror("setpgid");
        //Guardamos el PID, actualizamos el ultimo PID y sumamos un proceso activo
        item->pids[i] = pid;
        item->last_pid = pid;
        item->remaining++;
        //El padre cierra los extremos que ya no usa (obligatorio para que llegue EOF al lector)
        if (previous != STDIN_FILENO)
            close(previous);
        if (pipe_fd[1] >= 0)
            close(pipe_fd[1]);
        //La lectura de esta tuberia sera la entrada (previous) del siguiente mandato
        previous = pipe_fd[0] >= 0 ? pipe_fd[0] : STDIN_FILENO;
    }
    //Si quedo algun descriptor de lectura abierto tras el bucle, lo cerramos en el padre
    if (previous != STDIN_FILENO)
        close(previous);
    //Si no se pudo crear ningun hijo, restauramos senales, liberamos y salimos
    if (item->remaining == 0) {
        sigprocmask(SIG_SETMASK, &oldmask, NULL);
        free_job(item);
        return;
    }
    //Comprobamos si se lanzaron todos los mandatos de la linea
    complete = (i == line->ncommands);
    if (!complete) {
        /* Si fallo algun fork o pipe, terminamos los hijos ya creados */
        for (i = 0; i < item->count; i++) {
            if (item->pids[i] > 0)
                kill(item->pids[i], SIGTERM);
        }
    }
    //Si es en segundo plano (&) y todo se creo bien, lo anadimos al final de jobs
    if (line->background && complete) {
        item->id = next_job_id++;
        tail = &jobs;
        while (*tail != NULL)
            tail = &(*tail)->next;
        *tail = item;
        //Mostramos entre corchetes el PID del ultimo proceso como pide el enunciado
        printf("[%d]\n", (int)item->last_pid);
        fflush(stdout);
        sigprocmask(SIG_SETMASK, &oldmask, NULL);
    } else {
        /* Metemos el trabajo en la lista mientras esperamos a todos sus hijos */
        item->next = jobs;
        jobs = item;
        wait_for_job(item);
        remove_job(item);
        sigprocmask(SIG_SETMASK, &oldmask, NULL);
    }
}

/* Mandato interno cd: cambia de directorio y muestra la ruta absoluta actual */
static void builtin_cd(tcommand *command)
{
    const char *path;
    char *cwd;

    //cd admite como maximo 1 argumento (la ruta destino)
    if (command->argc > 2) {
        fprintf(stderr, "cd: demasiados argumentos\n");
        return;
    }
    //Si hay argumento lo usamos; si no, vamos al directorio HOME
    path = command->argc == 2 ? command->argv[1] : getenv("HOME");
    if (path == NULL) {
        fprintf(stderr, "cd: HOME no está definida\n");
        return;
    }
    //Cambiamos el directorio de trabajo del propio MiniShell
    if (chdir(path) == -1) {
        fprintf(stderr, "cd: %s\n", strerror(errno));
        return;
    }
    //Obtenemos e imprimimos la ruta absoluta nueva y liberamos la memoria de getcwd
    cwd = getcwd(NULL, 0);
    if (cwd == NULL)
        perror("getcwd");
    else {
        printf("%s\n", cwd);
        free(cwd);
    }
}

/* Mandato interno umask: consulta o modifica la mascara en octal (0xxx) */
static void builtin_umask(tcommand *command)
{
    const char *value;
    mode_t mask;
    mode_t old;
    int i;

    //umask admite como maximo 1 argumento
    if (command->argc > 2) {
        fprintf(stderr, "umask: demasiados argumentos\n");
        return;
    }
    //Si nos pasan argumento, validamos que sea '0' seguido de tres digitos octales (0-7)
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
        //Convertimos la cadena en base 8 y aplicamos la nueva mascara
        mask = (mode_t)strtoul(value, NULL, 8);
        umask(mask);
    }
    //Consultamos la mascara actual sin alterarla (ponemos 0, leemos la anterior y la restauramos)
    old = umask(0);
    umask(old);
    printf("%04o\n", (unsigned int)old);
}

/* Mandato interno jobs: muestra los trabajos activos en segundo plano */
//Implementamos el mandato interno jobs, que muestra por pantalla todos los trabajos que siguen corriendo en segundo plano.
static void builtin_jobs(void)
{
    //Listamos la tabla actual de trabajos

    //Puntero auxiliar para recorrer la lista enlazda
    job *item;

    //Conjutno de las señales donde meteremos SIGCHLD para bloquearla temporalmente
    sigset_t mask;

    //Guardamos la máscara anterior de señales anterior para restaurarla al salir de la función.
    sigset_t oldmask;

    //Vaciamos el conjunto de mask
    sigemptyset(&mask);

    //Añadimos la señal SIGCHLD al conjunto mask
    sigaddset(&mask, SIGCHLD);

    //Bloqueamos temporalmente SIGCHLD (guardando el estado previo en oldmask) mientras vamos a limpiar y recorrer la lista jobs
    sigprocmask(SIG_BLOCK, &mask, &oldmask);

    //Lo ponemos a 0 porque vamos a recorrerlo manualmente
    sigchld_received = 0;

    //Limpiamos y nos avisa con Done de cualquier trabajo que hubiese terminado justo antes de ejecutar jobs.
    reap_jobs(1);

    //Recorremos todos los trabajos que siguen vivos en la lista enlazada.
    for (item = jobs; item != NULL; item = item->next) {
        //Si son trabajos en segundo plano, los imprimimos
        if (item->id != 0)
            printf("[%d]+   Running\t%s\n", item->id, item->text);
    }

    //Restauramos la máscara de señales original.
    sigprocmask(SIG_SETMASK, &oldmask, NULL);
}

/* Mandato interno fg: pasa a primer plano el trabajo indicado o el ultimo */
static void builtin_fg(tcommand *command)
{
    job *item;
    job *chosen;
    char *end;
    long id;
    sigset_t mask;
    sigset_t oldmask;

    //Bloqueamos SIGCHLD y limpiamos trabajos que ya hubieran terminado
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    sigprocmask(SIG_BLOCK, &mask, &oldmask);
    sigchld_received = 0;
    reap_jobs(1);
    chosen = NULL;
    //fg admite 0 o 1 argumento (el numero de trabajo)
    if (command->argc > 2) {
        fprintf(stderr, "fg: demasiados argumentos\n");
        sigprocmask(SIG_SETMASK, &oldmask, NULL);
        return;
    }
    if (command->argc == 2) {
        //Convertimos el argumento a numero entero positivo de forma segura con strtol
        errno = 0;
        id = strtol(command->argv[1], &end, 10);
        if (errno != 0 || *end != '\0' || id < 1) {
            fprintf(stderr, "fg: identificador inválido\n");
            sigprocmask(SIG_SETMASK, &oldmask, NULL);
            return;
        }
        //Buscamos en la lista el trabajo con ese id
        for (item = jobs; item != NULL; item = item->next) {
            if (item->id == id)
                chosen = item;
        }
    } else {
        //Si no se indico numero, elegimos el trabajo con el id mas alto (el ultimo lanzado)
        for (item = jobs; item != NULL; item = item->next) {
            if (item->id != 0 && (chosen == NULL || item->id > chosen->id))
                chosen = item;
        }
    }
    //Si no se encontro ningun trabajo valido, avisamos y restauramos senales
    if (chosen == NULL) {
        fprintf(stderr, "fg: trabajo no encontrado\n");
        sigprocmask(SIG_SETMASK, &oldmask, NULL);
        return;
    }
    //Imprimimos el comando y reanudamos todo su grupo (-pgid) con SIGCONT
    printf("%s\n", chosen->text);
    fflush(stdout);
    if (kill(-chosen->pgid, SIGCONT) == -1 && errno != ESRCH)
        perror("kill");
    //Esperamos a que termine en primer plano, lo borramos de la lista y restauramos SIGCHLD
    wait_for_job(chosen);
    remove_job(chosen);
    sigprocmask(SIG_SETMASK, &oldmask, NULL);
}

/* Comprueba si el mandato es interno y lo ejecuta (devuelve 2 si es exit) */
static int run_builtin(tline *line)
{
    tcommand *command;
    const char *name;

    //Los mandatos internos solo se ejecutan si hay un unico mandato en la linea
    if (line->ncommands != 1 || line->commands[0].argc == 0)
        return 0;
    command = &line->commands[0];
    name = command->argv[0];
    //Si no coincide con ninguno de los 5 mandatos internos, devolvemos 0 para ejecutarlo fuera
    if (strcmp(name, "cd") != 0 && strcmp(name, "exit") != 0 &&
        strcmp(name, "umask") != 0 && strcmp(name, "jobs") != 0 &&
        strcmp(name, "fg") != 0)
        return 0;
    //Ningun mandato interno admite ejecutarse en background ni con redirecciones
    if (line->background || line->redirect_input != NULL ||
        line->redirect_output != NULL || line->redirect_error != NULL) {
        fprintf(stderr, "%s: no admite background ni redirecciones\n", name);
        return 1;
    }
    //Ejecutamos el mandato interno correspondiente; exit devuelve 2 para cerrar main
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

int main(void)
{
    //Buffer donde getline guarda la línea que escribes. getline reserva y agranda su memoria automaticamente
    char *input;

    //Copia limpia de input para guardarla como texto del comando en jobs, fg y avisos Done
    char *text;

    //Tamaño actual reservado en memoria para input (lo gestiona getline)
    size_t capacity;

    //Número de caracteres que leyó getline, o -1 si hubo EOF (Ctrl-D) o una señal la interrumpió
    ssize_t length;

    //Puntero a la estructura que devuelve tokenize(input) con los mandatos, argumentos, redirecciones y &.
    tline *line;

    //Código que devuelve run_builtin(linea): 0 = no es interno, 1 = interno ejecutado, 2 = el usuario exit
    int result;

    //Puuntero auxiliar al final de main para ir recorirendo y liberando la lista jobs antes de cerra el programa.
    job *item;


    //Obligatorio antes de llamar a getline la primera vez para que sepa que debe hacer el malloc inicial.
    input = NULL;
    capacity = 0;

    //Comprueba si la entreda es una terminal real (teclado) o un fichero/pipe redirigido. Solo usamos tcsetpgrp si es 1.
    interactive = isatty(STDIN_FILENO);

    //Guarda el grupo de procesos de la propia minishell para poder recuperar la terminal despues de ejecutar un trabajo en primer plano
    shell_pgid = getpgrp();
    
    //Captura Ctrl-C para que no cierre la minishell.
    set_signal(SIGINT, on_sigint);

    //Captura cuando termina un hijo para activar "sigchld_received"
    set_signal(SIGCHLD, on_sigchld);

    //Ignora Ctrl-\ en la minishell (los hijos luego lo restauran a SIG_DFL)
    set_signal(SIGQUIT, SIG_IGN);

    //Ignora SIGTTOU para que la minishell pueda recuperar la terminal con tcsetpgrp sin que el sistema la suspenda
    set_signal(SIGTTOU, SIG_IGN);

    //Bucle principal del interprete
    for (;;) {
        //si vale 1, lo devuelve y lo pone a 0 y llama a reap_jobs(1)
        if (sigchld_received) {
            sigchld_received = 0;
            reap_jobs(1);
        }

        //Imprime el prompt y vacía el buffer de salida inmediatamente (como no lleva \n, sin fflush no aparecería en pantalla antes de leer)
        printf("msh> ");
        fflush(stdout);

        //Limpia errno y se queda esperando a que escribas una línea
        errno = 0;
        length = getline(&input, &capacity, stdin);

        //Si getline falla o termina:
        if (length == -1) {
            if (errno == EINTR || interrupted || sigchld_received) {
                interrupted = 0;
                clearerr(stdin);
                continue;
            }
            break;
        }

        //Resetea el flag de Ctrl-C
        interrupted = 0;

        //Hace una copia en memoria dinámica de la línea original antes de pasársela a tokenize (por si el parser modifica input y para guardar el texto en jobs). Si falla por falta de memoria, sale
        text = strdup(input);
        if (text == NULL) {
            perror("strdup");
            break;
        }
        if (length > 0 && text[length - 1] == '\n')
            text[length - 1] = '\0';

        //Llama la libreria del parser para trocear la línea en mandatos, argumentos y redirecciones
        line = tokenize(input);

        //Ignora líneas vacías (cuando solo pulsas Enter).
        if (line != NULL && line->ncommands > 0) {

            //Prueba si es cd, umask, jobs, fg o exit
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
    free(input);
    while (jobs != NULL) {
        item = jobs;
        jobs = item->next;
        free_job(item);
    }
    return EXIT_SUCCESS;
}
