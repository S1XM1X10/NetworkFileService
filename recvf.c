#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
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
 * Sets the global volatile sig_atomic_t flag `active` to 0 when SIGINT or
 * SIGTERM is received so the server's accept loop exits.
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
 * Sets the global `should_reap` flag to 1 so the parent process reaps exited
 * children via waitpid() outside of signal context.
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
 * Registers handler() for SIGINT and SIGTERM (with both masked during
 * execution) and child_handler() for SIGCHLD. Uses sa_flags = 0 so signals
 * interrupt accept(), allowing the accept loop to reap children or shut down.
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
 * @brief Reads and logs all incoming bytes from a client socket in a child process.
 *
 * Looks up the client's numeric host and port via getnameinfo(), then reads
 * chunks of up to BUFSIZE bytes while `active` is non-zero and prints each
 * chunk to stdout. Closes the socket before returning.
 *
 * @param[in] sock    Connected client socket file descriptor (closed on return).
 * @param[in] rem     Pointer to the remote client's socket address structure.
 * @param[in] rem_len Size in bytes of the address structure pointed to by rem.
 * @return None.
 */
void 
read_data (int sock, struct sockaddr *rem, socklen_t rem_len)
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
 * @brief Entry point for a multi-process (forking) TCP receiver server.
 *
 * Installs signal handlers, opens a listening socket on argv[1] (or "15000"
 * by default), and accepts incoming connections. On each connection, calls
 * fork(): the child closes the listener and runs read_data(), while the parent
 * closes the client socket and reaps exited children with waitpid(WNOHANG)
 * when interrupted by SIGCHLD.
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

        if (fork() == 0) {
            close (listener);
            read_data (sock, (struct sockaddr *)&remote_host, remote_host_len);
            exit (EXIT_SUCCESS);
        }
        close (sock);
    }

    puts ("Shutting down");
    close (listener);

    return EXIT_SUCCESS;
}
