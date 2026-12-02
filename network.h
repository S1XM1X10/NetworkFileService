/**
 * @brief Opens a TCP connection to a remote host and service/port.
 *
 * Resolves the given host and service using getaddrinfo() (IPv4 or IPv6,
 * stream socket) and attempts to connect to each returned address until one
 * succeeds. Prints diagnostic messages to stderr on lookup or connection
 * failure.
 *
 * @param[in] host    Hostname or IP address string to connect to.
 * @param[in] service Service name or decimal port number string.
 * @return A connected socket file descriptor on success, or -1 on failure.
 */
int connect_inet(char *host, char *service);

/**
 * @brief Creates, binds, and listens on a TCP server socket.
 *
 * Uses getaddrinfo() with AI_PASSIVE to find a bindable local address for
 * the specified service/port, binds a stream socket to it, and marks it as
 * a passive listening socket. Prints diagnostic messages to stderr on error.
 *
 * @param[in] service    Service name or decimal port number string to bind to.
 * @param[in] queue_size Maximum length of the pending connections queue passed to listen().
 * @return A listening socket file descriptor on success, or -1 on failure.
 */
int open_listener(char *service, int queue_size);
