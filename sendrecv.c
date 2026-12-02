#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include <string.h>
#include "network.h"


#define BUFLEN 256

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

    struct pollfd pfds[] = 
        { { STDIN_FILENO, POLLIN, 0 }
        , { sock, POLLIN, 0 }
        };

    int active = 1;

    while (active) {
        int ready = poll (pfds, 2, -1);
        if (ready < 0) {
            perror ("poll");
            break;
        }

        if (pfds[0].revents) {
            bytes = read (STDIN_FILENO, buf, BUFLEN);
            if (bytes < 0) {
                perror ("read");
                active = 0;
            } else if (bytes == 0) {
                active = 0;
            } else {
                if (buf[bytes-1] == '\n') bytes--;
                printf ("Send %3d\n", bytes);
                sent = write (sock, buf, bytes);
                if (sent == -1) {
                    perror ("write");
                    active = 0;
                } else if (sent < bytes) {
                    printf ("Only %d bytes sent.\n", sent);
                }
            }
        }

        if (pfds[1].revents) {
            bytes = read (sock, buf, BUFLEN-1);

            if (bytes < 1) {
                perror ("socket read");
                active = 0;
            } else if (bytes == 0) {
                printf ("Connection closed.\n");
                active = 0;
            } else {
                buf[bytes] = 0;
                printf ("Recv %3d |%s|\n", bytes, buf);
            }
        }
    }

    close(sock);

    return EXIT_SUCCESS;
}
