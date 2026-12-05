P4
Authors: Akshit Garg - ag2578 Johnathan Persaud - jlp419

our program supports multiple client connections at once, as well as multiple open files per connection. 

Overall flow of program:

the main func accepts tcp connections and creates threads per client. each thread buffers incoming bytes, and uses parse_one_command to get the commands to execute using execute_command.

We use a single shared global_file_table_t (wrapping an arraylist_t and a pthread_mutex_t) that tracks every currently open file. Each open file entry tracks the filename, how many readers it has, and whether or not it has an active writer.

Each client session has its own private arraylist_t (clientFiles) holding client_file_t entries (the client's fd, kernel os_fd, mode, and filename).

we also added a function to the given arraylist files that allows removing an index of the user's choice

Multithreading:

each incoming connection is handled in its own thread, allowing multiple clients to send commands and transfer data at the same time. All threads share a single global_file_table_t, so all reads and updates to file state are synced with table->lock, a pthread_mutex_t. Checking read/write conflicts, calling openat(), and updaitng reader_count or active_writer all are fine with the mutex, which prevents two writers truncating the same file sumulatnously. The mutex is released before blocking socket IO so one slow client never stalls other threads. 

some Functions:

execute_command: The command handler takes a network request for a client session and executes it based on the command type. In the case of CMD_LI, we acquire the global table mutex, check its lock states, and send a formatted list back via the send_text method. In CMD_OP, we check for reader-writer lock conflicts and ensure the client fd isn't in use; if none, we open it relative to dir_fd and record it in the clientFiles and the global table. CMD_CL will look up the client fd and close the OS file descriptor; this will decrement the table reader count and clear the entry in clientFiles. We also clear the active writer lock if the file was opened in write mode. For CMD_RE and CMD_WR, we ensure the fd is open and in a compatible mode, then perform the requested service on the session os_fd and return TX|<len>|<bytes>| or OK|. In all cases where these operations fail, the appropriate error codes are returned via the method send_error; any request with CMD_INVALID will return ER|01|.

parse_one_command: This method parses the socket receive buffer, identifies the corresponding command by scanning the first two letters, and returns network_request or NULL if the buffer is incomplete. After doing so, we read the fields for the specified commands and ensure they are in a valid format. Once we are done parsing, we return the number of bytes we sifted through as an offset for future parsing via pointer. In the event of an error, we set the request type to CMD_INVALID and return the request so that ER|01| can be sent.

*client_thread: unpacks socket, table, and dirFd information from heap-allocated argument struct, and initializes per-session client fileslist. We set an arbitrary capacity and malloc a buffer of that size. While the connection between the client and us remains intact, we read from the clientSocket; if there's nothing to read, we assume the client has closed the connection and cease operation. If the data read from the socket is too large for the buffer, we resize the buffer and keep reading. We use a textBuffer to chunk raw bytes from the socket and append to buf using memcpy. We then run a loop to parse each command in the data and move the unexecuted commands up the buffer after successful execution. In any case where the execution result is less than 0, we terminate the socket connection and clean up all client data, free buf, and close the socket.

Main - start by ensuring argc is a valid number; we ignore SIGPIPE signals so if there is writing to a disconnected client or socket we don't crash the server. Open target directory dirFd in O_RDONLY | O_DIRECTORY. Initialize the global_file_table_t table, and open_listener creates a server that's ready to be interacted with. While the server is still active, we wait and accept any socket connection. We then create  client_arguments_t *clientArgs and initialize it. We use pthread_create to create a thread and pass the function client_thread, which takes a clientArgs struct and performs all necessary operations; we detach the thread to finish the loop and reclaim resources. When the server is shut down, we close the listening socket, destroy the table, and close the dirFD.




Error code notes: In addition to the standard error codes (00, 01, 10-14), OP with an already-in-use client fd returns ER|01|, and RE or WR on a descriptor opened in the wrong mode returns ER|12|.



TESTING STRATEGY:

We would run ./nfsd 15000 testdir in one terminal session, and then in another, run ./sendrecv localhost 15000

We would then run a bunch of commands, testing all of the commands we were required to add, making sure to test adding, deleting, and truncating to files, as well as trying the error cases. We also testing opening multiple terminal sessions and connecting them to the nfsd. With that, we testing multiple readers, trying and failing to do multiple writes, and having the writer block everything, including readers.


examples:

run LI| on empty dir, expect TX|0||

run OP|W|1|foo|, expect OK|

run WR|1|6|hello!| then CL|1|, expect OK| then OK|

run OP|R|2|foo| then RE|2|4|, expect OK| then TX|4|hell|

run RE|2|10| then RE|2|10| at EOF then CL|2|, expect TX|2|o!| then TX|0|| then OK|

reopen foo with OP|W|1|foo|, run WR|1|2|hi|, close and read back, expect TX|2|hi| (confirms truncation)

on one client, run OP|W|1|a| and OP|R|2|foo|, interleave WR/RE, then run LI|, expect w a and r foo

with 2 clients, both run OP|R|1|foo|, expect OK| on both and independent reads

while a reader holds foo, run OP|W|1|foo| from another client, expect ER|13|

after readers close, run OP|W|1|foo| from client 3, expect OK|, then run OP|R|1|foo| and OP|W|2|foo| from client 1, expect ER|14| on both

have client 1 run OP|W|1|foo| and exit (Ctrl-C) without CL|1|, then from client 2 run LI| and OP|W|1|foo|, expect - foo and OK|

send pipelined OP|W|1|p|WR|1|3|abc|CL|1| in one line, expect OK|OK|OK|

run OP|R|1|missing|, expect ER|11| (and missing not listed in LI|)

run CL|99| or RE|99|5|, expect ER|12|

run WR on an R fd or RE on a W fd, expect ER|12|

run BAD| or OP|X|1|a| then LI|, expect ER|01| and connection still works for LI|
