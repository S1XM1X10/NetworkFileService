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
 * Sets the global volatile sig_atomic_t flag `active` to 0 so the accept
 * and read loops exit cleanly after receiving SIGINT or SIGTERM.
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
 * Configures sigaction() without SA_RESTART (sa_flags = 0) so blocking
 * system calls like accept() or read() are interrupted when a termination
 * signal arrives, and masks both SIGINT and SIGTERM during handler execution.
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


#define BUFSIZE 256
#define HOSTSIZE 100
#define PORTSIZE 10
/**
 * @brief Reads and logs all incoming bytes from a single client socket.
 *
 * Resolves the client's numeric host and port via getnameinfo(), then loops
 * reading chunks of up to BUFSIZE bytes from the socket while `active` is
 * non-zero, printing each chunk to stdout. Closes the client socket before
 * returning on EOF, read error, or shutdown.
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
 * @brief Entry point for a sequential (single-client-at-a-time) TCP receiver.
 *
 * Installs signal handlers, opens a listening socket on argv[1] (or port
 * "15000" by default), and accepts incoming connections one at a time,
 * handling each client to completion in read_data() before accepting the next.
 * Exits with EXIT_FAILURE if opening the listener fails.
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
            continue;
        }

        read_data (sock, (struct sockaddr *)&remote_host, remote_host_len);
    }

    puts ("Shutting down");
    close (listener);

    return EXIT_SUCCESS;
}
