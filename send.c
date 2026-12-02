#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/socket.h>
#include <string.h>
#include <signal.h>
#include "network.h"


#define BUFLEN 256

/**
 * @brief Entry point for a simple one-way TCP client that sends stdin to a server.
 *
 * Validates that host and service arguments are provided, connects to the
 * remote endpoint using connect_inet(), and loops reading up to BUFLEN bytes
 * from standard input and writing them to the socket until EOF or write error.
 * Exits with EXIT_FAILURE if argument count is wrong or connection fails.
 *
 * @param[in] argc Number of command-line arguments (expects 3).
 * @param[in] argv Array of argument strings: argv[1] is host, argv[2] is service/port.
 * @return EXIT_SUCCESS after EOF or write loop terminates.
 */
int main(int argc, char **argv)
{
    int sock, bytes, sent;
    char buf[BUFLEN];

    if (argc != 3) {
	printf("Specify host and service\n");
	exit(EXIT_FAILURE);
    }

    sock = connect_inet(argv[1], argv[2]);
    if (sock < 0) exit(EXIT_FAILURE);

    while ((bytes = read(STDIN_FILENO, buf, BUFLEN)) > 0) {
	printf("%d bytes read\n", bytes);

	sent = write(sock, buf, bytes);
	printf("%d bytes sent\n", sent);
	if (sent == -1) {
	    perror("write");
	    break;
	} else if (sent < bytes) {
	    printf("Only %d bytes sent\n", sent);
	}
    }

    close(sock);

    return EXIT_SUCCESS;
}
