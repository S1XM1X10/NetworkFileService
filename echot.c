#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <pthread.h>
#include <ctype.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <netdb.h>
#include <signal.h>
#include <errno.h>
#include "network.h"

#define QUEUE_SIZE 8

volatile sig_atomic_t active = 1;

/**
 * @brief Signal handler that requests graceful server shutdown.
 *
 * Sets the global volatile sig_atomic_t flag `active` to 0 so the accept
 * loop and active worker threads terminate on SIGINT or SIGTERM.
 *
 * @param[in] signum Signal number delivered to the process (unused).
 * @return None.
 */
void
handler (int signum)
{
    active = 0;
}

/**
 * @brief Installs signal handlers for SIGINT and SIGTERM.
 *
 * Registers handler() via sigaction() with sa_flags = 0 (no SA_RESTART) so
 * blocking calls like accept() wake up on shutdown signals, while masking
 * SIGINT and SIGTERM during handler execution.
 *
 * @return None.
 */
void 
install_handlers ()
{
    struct sigaction act;
    act.sa_handler = handler;
    act.sa_flags = 0;
    sigemptyset(&act.sa_mask);
    sigaddset(&act.sa_mask, SIGINT);
    sigaddset(&act.sa_mask, SIGTERM);

    sigaction(SIGINT, &act, NULL);
    sigaction(SIGTERM, &act, NULL);
}


struct arg {
    struct sockaddr_storage rem;
    socklen_t rem_len;
    int sock;
};


#define BUFSIZE 256
#define HOSTSIZE 100
#define PORTSIZE 10
/**
 * @brief Thread worker function that case-swaps and echoes client data.
 *
 * Unpacks the heap-allocated `struct arg`, resolves the client's numeric host
 * and port, and loops reading up to BUFSIZE bytes from arg->sock. For each
 * chunk, swaps uppercase/lowercase ASCII letters, sleeps 1 second (to simulate
 * slow work and highlight concurrency), and writes the result back to the
 * socket. Closes arg->sock and frees arg_ on exit.
 *
 * @param[in] arg_ Pointer to a heap-allocated `struct arg` holding the client socket and address.
 * @return Always returns NULL.
 */
void *
worker (void *arg_)
{
    struct arg *arg = arg_;
    
    char buf[BUFSIZE + 1], host[HOSTSIZE], port[PORTSIZE];
    int bytes, error;

    error = getnameinfo((struct sockaddr *)&arg->rem, arg->rem_len, host, HOSTSIZE, port, PORTSIZE, NI_NUMERICSERV);
    if (error) {
        fprintf (stderr, "getnameinfo: %s\n", gai_strerror(error));
        strcpy (host, "??");
        strcpy (port, "??");
    }

    printf("Connection from %s:%s\n", host, port);

    while (active && (bytes = read(arg->sock, buf, BUFSIZE)) > 0) {
        buf[bytes] = '\0';
        printf ("[%s:%s] read %d bytes |%s|\n", host, port, bytes, buf);

        // transform data
        for (int i = 0; i < bytes; i++) {
            if (isupper (buf[i])) {
                buf[i] = tolower (buf[i]);
            } else if (islower (buf[i])) {
                buf[i] = toupper (buf[i]);
            }
        }
        sleep (1);

        write (arg->sock, buf, bytes);
    }

    if (bytes == 0) {
        printf ("[%s:%s] got EOF\n", host, port);
    } else if (bytes == -1) {
        printf ("[%s:%s] terminating: %s\n", host, port, strerror(errno));
    } else {
        printf ("[%s:%s] terminating\n", host, port);
    }

    close (arg->sock);
    free (arg);

    return NULL;
}

/**
 * @brief Entry point for a multithreaded case-swapping TCP echo server.
 *
 * Installs signal handlers, opens a listening socket on argv[1] (or "15000"
 * by default), and accepts incoming connections. For each accepted client,
 * allocates a `struct arg`, spawns a pthread running worker(), and detaches
 * the thread with pthread_detach() so its resources are reclaimed automatically.
 *
 * @param[in] argc Number of command-line arguments.
 * @param[in] argv Array of argument strings; optional argv[1] specifies port/service.
 * @return EXIT_SUCCESS after shutdown signal is received and listener is closed.
 */
int
main (int argc, char **argv)
{
    char *service = argc == 2 ? argv[1] : "15000";

    install_handlers ();
	
    int listener = open_listener (service, QUEUE_SIZE);
    if (listener < 0) exit (EXIT_FAILURE);
    
    printf("Listening for incoming connections on %s\n", service);

    while (active) {
        struct arg *arg = malloc (sizeof (struct arg));
        arg->rem_len = sizeof (arg->rem);
        arg->sock = accept (listener, 
            (struct sockaddr *)&arg->rem,
            &arg->rem_len);
        
        if (arg->sock < 0) {
            perror ("accept");
            free (arg);
            continue;
        }

        pthread_t tid;
        int r = pthread_create (&tid, NULL, worker, arg);
        if (r != 0) {
            fprintf (stderr, "thread: %s\n", strerror (r));
            free (arg);
            continue;
        }

        pthread_detach (tid);
    }

    puts ("Shutting down");
    close (listener);

    return EXIT_SUCCESS;
}
