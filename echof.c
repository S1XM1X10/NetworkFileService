#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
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
 * loop terminates when SIGINT or SIGTERM is received.
 *
 * @param[in] signum Signal number delivered to the process (unused).
 * @return None.
 */
void
handler (int signum)
{
    active = 0;
}

volatile sig_atomic_t should_reap = 0;

/**
 * @brief Signal handler for SIGCHLD that flags terminated child processes for reaping.
 *
 * Sets the global `should_reap` flag to 1 so the parent process can safely
 * reap zombie child processes via waitpid() in the main loop.
 *
 * @param[in] signum Signal number delivered to the process (unused).
 * @return None.
 */
void
child_handler (int signum)
{
    should_reap = 1;
}

/**
 * @brief Installs signal handlers for SIGINT, SIGTERM, and SIGCHLD.
 *
 * Registers handler() for SIGINT and SIGTERM (masking both during handler
 * execution) and child_handler() for SIGCHLD. Uses sa_flags = 0 so signals
 * interrupt accept() for child reaping or graceful shutdown.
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

    act.sa_handler = child_handler;
    sigemptyset (&act.sa_mask);

    sigaction (SIGCHLD, &act, NULL);
}


#define BUFSIZE 256
#define HOSTSIZE 100
#define PORTSIZE 10
/**
 * @brief Child process handler that case-swaps and echoes client data.
 *
 * Resolves the client's numeric host and port via getnameinfo(), then loops
 * reading up to BUFSIZE bytes from sock. Swaps uppercase/lowercase ASCII
 * letters in the buffer, sleeps 1 second to simulate work, and writes the
 * transformed bytes back to the client. Closes sock before returning.
 *
 * @param[in] sock    Connected client socket file descriptor (closed on return).
 * @param[in] rem     Pointer to the remote client's socket address structure.
 * @param[in] rem_len Size in bytes of the address structure pointed to by rem.
 * @return None.
 */
void 
worker (int sock, struct sockaddr *rem, socklen_t rem_len)
{
    char buf[BUFSIZE + 1], host[HOSTSIZE], port[PORTSIZE];
    int bytes, error;

    error = getnameinfo(rem, rem_len, host, HOSTSIZE, port, PORTSIZE, NI_NUMERICSERV);
    if (error) {
        fprintf (stderr, "getnameinfo: %s\n", gai_strerror(error));
        strcpy (host, "??");
        strcpy (port, "??");
    }

    printf("Connection from %s:%s\n", host, port);

    while (active && (bytes = read(sock, buf, BUFSIZE)) > 0) {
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

        write (sock, buf, bytes);
    }

    if (bytes == 0) {
        printf ("[%s:%s] got EOF\n", host, port);
    } else if (bytes == -1) {
        printf ("[%s:%s] terminating: %s\n", host, port, strerror(errno));
    } else {
        printf ("[%s:%s] terminating\n", host, port);
    }

    close (sock);
}

/**
 * @brief Entry point for a multi-process (forking) case-swapping TCP echo server.
 *
 * Installs signal handlers, opens a listening socket on argv[1] (or "15000"
 * by default), and accepts connections. Forks a child process for each client
 * (closing the listener in the child and running worker()) while the parent
 * closes the client socket and reaps completed children using waitpid(WNOHANG).
 *
 * @param[in] argc Number of command-line arguments.
 * @param[in] argv Array of argument strings; optional argv[1] specifies port/service.
 * @return EXIT_SUCCESS after shutdown signal is received and listener is closed.
 */
int
main (int argc, char **argv)
{
    struct sockaddr_storage remote_host;
    socklen_t remote_host_len;

    char *service = argc == 2 ? argv[1] : "15000";

    install_handlers ();
	
    int listener = open_listener (service, QUEUE_SIZE);
    if (listener < 0) exit (EXIT_FAILURE);
    
    printf("Listening for incoming connections on %s\n", service);

    while (active) {
        remote_host_len = sizeof(remote_host);
        int sock = accept (listener, 
            (struct sockaddr *)&remote_host,
            &remote_host_len);
        
        if (sock < 0) {
            perror ("accept");

            if (should_reap) {
                // clean up any dead children
                should_reap = 0;
                pid_t child;
                int status;
                while ((child = waitpid (-1, &status, WNOHANG)) > 0) {
                    printf ("Child %d complete\n", child);
                }
            }
            continue;
        }

        pid_t child = fork ();
        if (child == 0) {
            close (listener);
            worker (sock, (struct sockaddr *)&remote_host, remote_host_len);
            exit (EXIT_SUCCESS);
        }
        close (sock);
        printf ("Spawn child %d\n", child);
    }

    puts ("Shutting down");
    close (listener);

    return EXIT_SUCCESS;
}
