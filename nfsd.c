#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <netdb.h>
#include <errno.h>
#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include "arraylist.h"
#include "network.h"
#include <pthread.h>
#include <fcntl.h>
#include <dirent.h>
#include <signal.h>


typedef struct {
    char *filename;
    int reader_count;
    int active_writer;
} global_file_t;

typedef struct {
    arraylist_t entries;
    pthread_mutex_t lock;
} global_file_table_t;

typedef struct {
    int client_fd;
    int os_fd;
    char mode;
    char *filename;
} client_file_t;

typedef struct {
    int client_socket;
    global_file_table_t *table;
    int dir_fd;
}client_arguments_t;


typedef enum {
    CMD_LI,
    CMD_OP,
    CMD_CL,
    CMD_RE,
    CMD_WR,
    CMD_INVALID
} cmd_type_t;


typedef struct {
    cmd_type_t type;
    char mode;          
    int fd;             
    char *filename;     
    size_t byte_count; 
    char *bytes;     
    int error_code;    
} network_request;

/**
 * @brief Initializes the shared global open-file table and its mutex.
 *
 * Allocates the underlying arraylist with an initial capacity of 16 entries
 * and initializes `table->lock`. Destroys the arraylist if mutex initialization
 * fails so no resources are leaked.
 *
 * @param[out] table Pointer to the `global_file_table_t` to initialize.
 * @return 0 on success, or -1 if arraylist or mutex initialization fails.
 */
int global_table_init (global_file_table_t *table) {
    if (al_init(&table->entries, 16) == -1) return -1;
    if (pthread_mutex_init(&table->lock, NULL) != 0) {
        al_destroy(&table->entries);
        return -1;
    }

    return 0;
}

/**
 * @brief Destroys the shared global open-file table and frees remaining entries.
 *
 * Pops and frees any `global_file_t` entries still in `table->entries`, then
 * destroys both the arraylist and `table->lock`. Should only be called once
 * no worker threads are accessing `table`.
 *
 * @param[in,out] table Pointer to the `global_file_table_t` to destroy.
 * @return 0 on success, or -1 if destroying the arraylist or mutex fails.
 */
int global_table_destroy (global_file_table_t *table) {
    while (al_length(&table->entries) > 0) {
        global_file_t *entry = al_pop(&table->entries);
        free(entry->filename);
        free(entry);
    }
    if (al_destroy(&table->entries) == -1) return -1;
    if (pthread_mutex_destroy(&table->lock) != 0) return -1;

    return 0;
}

/**
 * @brief Finds the index of a filename in the global open-file table.
 *
 * Performs a linear scan of `table->entries` comparing `filename` with
 * `strcmp()`. Caller must hold `table->lock` before calling this function.
 *
 * @param[in] table    Pointer to the global file table (must be locked by caller).
 * @param[in] filename Null-terminated filename to search for.
 * @return Zero-based index of the matching entry, or -1 if not found.
 */
static int find_global_index_locked(global_file_table_t *table, const char *filename) {
    unsigned len = al_length(&table->entries);

    for (unsigned i = 0; i < len; i++) {
        global_file_t *entry = table->entries.data[i];
        if(strcmp(entry->filename, filename) == 0) {
            return (int)i;
        }
    }

    return -1;
}

/**
 * @brief Atomically checks file locks, opens a file, and updates the global table.
 *
 * Acquires `table->lock`, verifies that opening `filename` in `mode` (`'R'` or
 * `'W'`) does not violate the single-writer/multiple-readers rules, and opens
 * the file inside `dir_fd` via `openat()` (creating/truncating when `mode == 'W'`).
 * Only updates `table->entries` after `openat()` succeeds so failed opens (such
 * as missing files) do not leave stale lock entries behind.
 *
 * @param[in,out] table     Pointer to the shared global file table.
 * @param[in]     dir_fd    Open file descriptor for the server's target directory.
 * @param[in]     filename  Null-terminated name of the file to open.
 * @param[in]     mode      Open mode (`'R'` for reading or `'W'` for writing).
 * @param[out]    out_os_fd Output pointer receiving the opened OS file descriptor on success.
 * @param[out]    out_err   Output pointer receiving a protocol error code (`0`, `1`, `10`,
 *                          `11`, `13`, or `14`) on failure.
 * @return 0 on success, or -1 on invalid mode, lock conflict, or system/allocation failure.
 */
int global_try_open(global_file_table_t *table, int dir_fd, const char *filename, char mode, int *out_os_fd, int *out_err) {
    if (mode != 'W' && mode != 'R') {
        *out_err = 1;
        return -1;
    }

    pthread_mutex_lock(&table->lock);


    int index = find_global_index_locked(table, filename);

    global_file_t *entry;

    if (index >= 0) {
        entry = table->entries.data[index];
    } else {
        entry = NULL;
    }

    if (entry && entry->active_writer) {
        *out_err = 14;
        pthread_mutex_unlock(&table->lock);
        return -1;
    }

    if(mode == 'W' && entry && entry->reader_count > 0) {
        *out_err = 13;
        pthread_mutex_unlock(&table->lock);
        return -1;
    }

    int os_fd;

    if (mode == 'R') {
        os_fd = openat(dir_fd, filename, O_RDONLY);
    } else {
        os_fd = openat(dir_fd, filename, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    }

    if (os_fd < 0) {
        if (errno == ENOENT) *out_err = 11;
        else *out_err = 10;

        pthread_mutex_unlock(&table->lock);
        return -1;
    }

    if (entry == NULL) {
        entry = malloc(sizeof(global_file_t));
        char *name_copy = strdup(filename);
        if (!entry || !name_copy) {
            free(entry);
            free(name_copy);
            close(os_fd);
            *out_err = 0;
            pthread_mutex_unlock(&table->lock);
            return -1;
        }


        entry->filename = name_copy;
        if (mode == 'R') {
            entry->reader_count = 1;
            entry->active_writer = 0;
        } else {
            entry->reader_count = 0;
            entry->active_writer = 1;
        }

        if (al_append(&table->entries, entry) == -1) {
            free(entry->filename);
            free(entry);
            close(os_fd);
            *out_err = 0;
            pthread_mutex_unlock(&table->lock);
            return -1;
        }
    } else {
        entry->reader_count++;
    }

    *out_os_fd = os_fd;
    pthread_mutex_unlock(&table->lock);
    return 0;
}

/**
 * @brief Releases one reader or writer reference for a file in the global table.
 *
 * Acquires `table->lock`, locates `filename`, decrements `reader_count` (for
 * `'R'`) or clears `active_writer` (for `'W'`), and removes and frees the
 * entry if no readers or writers remain.
 *
 * @param[in,out] table    Pointer to the shared global file table.
 * @param[in]     filename Null-terminated name of the file being closed.
 * @param[in]     mode     Mode (`'R'` or `'W'`) under which the handle was opened.
 * @return None.
 */
void global_close(global_file_table_t *table, const char *filename, char mode) {
    pthread_mutex_lock(&table->lock);

    int index = find_global_index_locked(table, filename);

    if (index >= 0) {
        global_file_t *entry = table->entries.data[index];

        if (mode == 'R' && entry->reader_count > 0) {
            entry->reader_count--;
        } else if (mode == 'W') {
            entry->active_writer = 0;
        }

        if (entry->reader_count == 0 && entry->active_writer == 0) {
            al_remove_index(&table->entries, (unsigned)index);
            free(entry->filename);
            free(entry);
        }
    }

    pthread_mutex_unlock(&table->lock);
}

/**
 * @brief Queries the current open status character for a file.
 *
 * Acquires `table->lock`, looks up `filename`, and reports whether it is
 * currently open for writing, open for reading, or closed. Used when building
 * responses to the `LI` command.
 *
 * @param[in,out] table    Pointer to the shared global file table.
 * @param[in]     filename Null-terminated name of the file to inspect.
 * @return `'w'` if open for writing, `'r'` if open for reading, or `'-'` if not open.
 */
char global_get_status(global_file_table_t *table, const char *filename) {
    pthread_mutex_lock(&table->lock);

    int index = find_global_index_locked(table, filename);
    char status = '-';
    if (index >= 0) {
        global_file_t *entry = table->entries.data[index];

        if (entry->active_writer) {
            status = 'w';
        } else if (entry->reader_count > 0) {
            status = 'r';
        }
    }

    pthread_mutex_unlock(&table->lock);
    return status;
}

/**
 * @brief Looks up an open file entry in a client's descriptor list.
 *
 * Scans `cfiles` for an entry whose `client_fd` matches the requested
 * descriptor number, optionally writing its arraylist index to `*out_index`.
 *
 * @param[in]  cfiles    Pointer to the client's `arraylist_t` of `client_file_t *` entries.
 * @param[in]  client_fd Client-chosen file descriptor number to locate.
 * @param[out] out_index Optional output pointer receiving the entry's index in `cfiles`
 *                       when found (may be NULL).
 * @return Pointer to the matching `client_file_t`, or NULL if not found.
 */
client_file_t *client_find_file(arraylist_t *cfiles, int client_fd, unsigned *out_index) {
    unsigned len = al_length(cfiles);

    for (unsigned i = 0; i < len; i++) {
        client_file_t *cf = cfiles->data[i];

        if (cf->client_fd == client_fd) {
            if (out_index) {
                *out_index = i;
            }
            return cf;
        }
    }
    return NULL;
}

/**
 * @brief Opens a file for a client and records it in the client's fd table.
 *
 * Verifies that `client_fd` is not already in use by this client, acquires the
 * file globally and on disk via global_try_open(), and appends a new
 * `client_file_t` entry to `cfiles`. Rolls back the OS descriptor and global
 * lock entry if memory allocation or arraylist append fails.
 *
 * @param[in,out] cfiles    Pointer to the client's `arraylist_t` of open files.
 * @param[in,out] table     Pointer to the shared global file table.
 * @param[in]     dir_fd    Open file descriptor for the server's target directory.
 * @param[in]     client_fd Client-chosen file descriptor number for this open handle.
 * @param[in]     filename  Null-terminated name of the file to open.
 * @param[in]     mode      Open mode (`'R'` for reading or `'W'` for writing).
 * @param[out]    out_err   Output pointer receiving a protocol error code on failure.
 * @return 0 on success, or -1 if `client_fd` is already open, locking fails, or an error occurs.
 */
int client_open_file(arraylist_t *cfiles, global_file_table_t *table, int dir_fd, int client_fd, const char *filename, char mode, int *out_err) {
    if (client_find_file(cfiles, client_fd, NULL) != NULL) {
        *out_err = 1;
        return -1;
    }

    int os_fd = -1;
    if (global_try_open(table, dir_fd, filename, mode, &os_fd, out_err) == -1) {
        return -1;
    }

    client_file_t *cf = malloc(sizeof(client_file_t));
    char *name_copy = strdup(filename);

    if (!cf || !name_copy) {
        free(cf);
        free(name_copy);
        close(os_fd);
        global_close(table, filename, mode);
        *out_err = 0;
        return -1;
    }

    cf->client_fd = client_fd;
    cf->os_fd = os_fd;
    cf->mode = mode;
    cf->filename = name_copy;

    if (al_append(cfiles, cf) == -1) {
        free(cf->filename);
        free(cf);
        close(os_fd);
        global_close(table, filename, mode);
        *out_err = 0;
        return -1;
    }

    return 0;
}

/**
 * @brief Closes a single open file descriptor for a client.
 *
 * Searches `cfiles` for `client_fd`; if present, closes its OS file descriptor,
 * releases its reference in `table` via global_close(), removes it from `cfiles`,
 * and frees the `client_file_t` and its filename string.
 *
 * @param[in,out] cfiles    Pointer to the client's `arraylist_t` of open files.
 * @param[in,out] table     Pointer to the shared global file table.
 * @param[in]     client_fd Client-chosen file descriptor number to close.
 * @param[out]    out_err   Output pointer set to `12` ("File is not open") if not found.
 * @return 0 on success, or -1 if `client_fd` is not currently open for this client.
 */
int client_close_file(arraylist_t *cfiles, global_file_table_t *table, int client_fd, int *out_err) {
    unsigned index = 0;
    client_file_t *cf = client_find_file(cfiles, client_fd, &index);

    if (!cf) {
        *out_err = 12;
        return -1;
    }

    close(cf->os_fd);
    global_close(table, cf->filename, cf->mode);
    al_remove_index(cfiles, index);
    free(cf->filename);
    free(cf);

    return 0;
}

/**
 * @brief Closes and frees all remaining open files for a disconnecting client.
 *
 * Pops every `client_file_t` left in `cfiles`, closes its OS file descriptor,
 * releases its lock in `table` via global_close(), frees its memory, and
 * destroys `cfiles` so no file locks or memory leak on abrupt disconnects.
 *
 * @param[in,out] cfiles Pointer to the client's `arraylist_t` of open files.
 * @param[in,out] table  Pointer to the shared global file table.
 * @return None.
 */
void client_cleanup_all(arraylist_t *cfiles, global_file_table_t *table) {
    while (al_length(cfiles) > 0) {

        client_file_t *cf = al_pop(cfiles);
        close(cf->os_fd);
        global_close(table, cf->filename, cf->mode);
        free(cf->filename);
        free(cf);
    }
    
    al_destroy(cfiles);
}

/**
 * @brief Frees a dynamically allocated network_request and its owned buffers.
 *
 * Releases `req->filename`, `req->bytes`, and the `network_request` struct
 * itself. Safely returns without doing anything if `req` is NULL.
 *
 * @param[in] req Pointer to the network_request to free (may be NULL).
 * @return None.
 */
void free_request(network_request *req) {
    if (!req) return;
    free(req->filename);
    free(req->bytes);
    free(req);
}

/**
 * @brief Parses and validates an ASCII non-negative decimal integer in a slice.
 *
 * Scans characters in the half-open range `[start, end)`, ensuring the slice is
 * non-empty, contains only ASCII digits (`'0'`–`'9'`, leading zeros allowed),
 * and does not overflow `INT_MAX`. On success, stores the parsed integer in
 * `*fileD`. Does not modify `*fileD` on failure.
 *
 * @param[in]  start Pointer to the first character of the numeric field.
 * @param[in]  end   Pointer one past the last character of the numeric field.
 * @param[out] fileD Output pointer receiving the parsed non-negative integer.
 * @return 1 if the slice represents a valid non-negative `int`, or 0 otherwise.
 */
int check_legal_fd (const char *start, const char *end, int *fileD){

    if(start == NULL || end == NULL || start >= end){
        return 0;
    }

    int val = 0;
    for(const char *p = start; p < end; p++){

        if(!isdigit((unsigned char)*p)){
            return 0;
        }

        int digit = *p - '0';

        if(val > (INT_MAX - digit) / 10){
            return 0;
        }

        val = val * 10 + digit;
    }

    *fileD = val;
    return 1;
}

/**
 * @brief Parses a single protocol command from a client input buffer.
 *
 * Inspects `buf` (of length `buf_len`) for one complete `|`-delimited protocol
 * message (`LI`, `CL`, `RE`, `OP`, or `WR`). If the buffer does not yet hold
 * a complete message (e.g., missing a terminating `|` or incomplete `WR` payload),
 * returns NULL without setting `*bytes_consumed` so the caller can read more
 * bytes. If a complete message is present—even if its fields or command code
 * are invalid—allocates and returns a `network_request` (with `type` set to
 * `CMD_INVALID` and `error_code = 1` on syntax errors) and writes the number
 * of bytes to advance past the message into `*bytes_consumed`. Note that `WR`
 * payloads may contain arbitrary bytes (including `|` and `\0`), so parsing
 * reads `payloadLen` raw bytes before checking for the trailing `|`.
 *
 * @param[in]  buf            Pointer to the raw byte buffer read from the client socket.
 * @param[in]  buf_len        Number of valid bytes currently available in `buf`.
 * @param[out] bytes_consumed Output pointer set to the byte length of the consumed message
 *                            when a non-NULL `network_request` is returned.
 * @return Heap-allocated `network_request` (caller must free with free_request()),
 *         or NULL if the message is incomplete or memory allocation fails.
 */
network_request *parse_one_command(const char *buf, size_t buf_len, size_t *bytes_consumed) {
    if (buf_len < 3) return NULL;

    network_request *req = calloc(1, sizeof(network_request));
    if (!req) return NULL;

    if (buf[2] != '|') {
        req->type = CMD_INVALID;
        req->error_code = 1;
        const char *bar = memchr(buf, '|', buf_len);
        if (!bar) {
            free(req);
            return NULL;
        }
        *bytes_consumed = (size_t)(bar - buf) + 1;
        return req;
    }

    char c0 = buf[0];
    char c1 = buf[1];
    const char *fieldStart = buf + 3;
    size_t fieldLen = buf_len - 3;



    // LI
    if(c0 == 'L' && c1 == 'I'){
        req->type = CMD_LI;
        *bytes_consumed = 3;
        return req;
    }

    // CL|<fd>|
    if(c0 == 'C' && c1 == 'L'){

        const char *fdEnd = memchr(fieldStart, '|', fieldLen);
        
        if (!fdEnd) { 
            free(req); 
            return NULL; 
        }

        int fdValue = 0;
        if(!check_legal_fd(fieldStart, fdEnd, &fdValue)){
            req->type = CMD_INVALID;
            req->error_code = 1;
        } else {
            req->type = CMD_CL;
            req->fd = fdValue;
        }
        *bytes_consumed = (size_t)(fdEnd - buf) + 1;
        return req;
    }

    //RE|<fd>|<byte_count>|
    if(c0 == 'R' && c1 == 'E'){
        const char *fdEnd = memchr(fieldStart, '|', fieldLen);
        
        if (!fdEnd) { 
            free(req); 
            return NULL; 
        }

        const char *byteCountStart = fdEnd + 1;
        size_t remainingBytesAfterFd = buf_len - (size_t)(byteCountStart - buf);  
        const char *byteCountEnd = memchr(byteCountStart, '|', remainingBytesAfterFd);
        if(!byteCountEnd){
            free(req);
            return NULL;
        }

        int fdVal = 0;
        int byteCountVal = 0;
        if(!check_legal_fd(fieldStart, fdEnd, &fdVal) || !check_legal_fd(byteCountStart, byteCountEnd, &byteCountVal)){
            req->type = CMD_INVALID;
            req->error_code = 1;
        } else {
            req->type = CMD_RE;
            req->fd = fdVal;
            req->byte_count = byteCountVal;
        }
        *bytes_consumed = (size_t)(byteCountEnd - buf) + 1;
        return req;
    }

    // OP|<mode>|<fd>|<filename>|
    if (c0 == 'O' && c1 == 'P'){
        const char *modeEnd = memchr(fieldStart, '|', fieldLen);
        if(!modeEnd){
            free(req);
            return NULL;
        }

        const char *fdStart = modeEnd + 1;
        size_t remainingBytesAfterMode = buf_len - (size_t)(fdStart - buf);
        const char *fdEnd = memchr(fdStart, '|', remainingBytesAfterMode);
        if(!fdEnd){
            free(req);
            return NULL;
        }

        const char *filenameStart = fdEnd + 1;
        size_t remainingBytesAfterFd = buf_len - (size_t)(filenameStart - buf);
        const char *filenameEnd = memchr(filenameStart, '|', remainingBytesAfterFd);
        if(!filenameEnd){
            free(req);
            return NULL;
        }

        size_t modeLen = (size_t)(modeEnd - fieldStart);
        char mode = fieldStart[0];
        int fdVal = 0;
        size_t filenameLen = (size_t)(filenameEnd - filenameStart);
        int badFilename = (filenameLen == 0 || memchr(filenameStart, '/', filenameLen) != NULL);

        if(modeLen != 1 || (mode != 'R' && mode != 'W') || !check_legal_fd(fdStart, fdEnd, &fdVal) || badFilename){
            req->type = CMD_INVALID;
            req->error_code = 1;
        } else {
            req->type = CMD_OP;
            req->fd = fdVal;
            req->mode = mode;
            req->filename = malloc(filenameLen + 1);
            if(!req->filename){
                free(req);
                return NULL;
            }
            memcpy(req->filename, filenameStart, filenameLen);
            req->filename[filenameLen] = '\0';
        }

        *bytes_consumed = (size_t)(filenameEnd - buf) + 1;
        return req;
    }

    // WR|<fd>|<payload_len>|<bytes>|
    if (c0 == 'W' && c1 == 'R') {
        
        const char *fdEnd = memchr(fieldStart, '|', fieldLen);
        if (!fdEnd) {
            free(req);
            return NULL;
        }

        const char *payloadLenStart = fdEnd + 1;
        size_t remainingBytesAfterFd = buf_len - (size_t)(payloadLenStart - buf);
        const char *payloadLenEnd = memchr(payloadLenStart, '|', remainingBytesAfterFd);
        if (!payloadLenEnd) {
            free(req);
            return NULL;
        }

        int fdVal = 0;
        int payloadLen = 0;
        if (!check_legal_fd(fieldStart, fdEnd, &fdVal) || !check_legal_fd(payloadLenStart, payloadLenEnd, &payloadLen)) {
            req->type = CMD_INVALID;
            req->error_code = 1;
            *bytes_consumed = (size_t)(payloadLenEnd - buf) + 1;
            return req;
        }

        const char *payloadStart = payloadLenEnd + 1;
        size_t headerLen = (size_t)(payloadStart - buf);
        size_t totalMsgLen = headerLen + (size_t)payloadLen + 1; 

        if (buf_len < totalMsgLen) {
            free(req);
            return NULL;
        }

        if (payloadStart[payloadLen] != '|') {
            req->type = CMD_INVALID;
            req->error_code = 1;
        } else {
            req->type = CMD_WR;
            req->fd = fdVal;
            req->byte_count = (size_t)payloadLen;
            req->bytes = malloc((size_t)payloadLen + 1);
            if (!req->bytes) {
                free(req);
                return NULL;
            }
            memcpy(req->bytes, payloadStart, (size_t)payloadLen);
            req->bytes[payloadLen] = '\0';
        }

        *bytes_consumed = totalMsgLen;
        return req;
    }

    //Any unknown command that is 2 letters
    req->type = CMD_INVALID;
    req->error_code = 1;
    *bytes_consumed = 3;
    return req;
}

/**
 * @brief Reliably transmits all requested bytes over a socket descriptor.
 *
 * Loops over `write()` until all `len` bytes from `buf` have been sent,
 * automatically retrying if interrupted by a signal (`EINTR`). Aborts
 * immediately if `write()` returns 0 or encounters a non-recoverable socket
 * error (such as `EPIPE` or `ECONNRESET`).
 *
 * @param[in] sock Connected socket file descriptor to write to.
 * @param[in] buf  Pointer to the buffer containing the bytes to send.
 * @param[in] len  Total number of bytes to transmit from `buf`.
 * @return 0 if all `len` bytes were written, or -1 on socket write failure.
 */
static int send_all_bytes(int socket, const void *buf, size_t len){
    const char *p = (const char *)buf;
    size_t sent = 0;
    while(sent < len){
        ssize_t n = write(socket, p + sent, len - sent);
        if(n < 0){
            if(errno == EINTR){
                continue;
            }
            return -1;
        }
        if(n == 0){
            return -1;
        }
        sent += (size_t)n;
    }

    return 0;
}

/**
 * @brief Sends a protocol success acknowledgment (`OK|`) to the client.
 *
 * Transmits the fixed 3-byte `OK|` frame with no trailing newline via
 * `send_all_bytes`.
 *
 * @param[in] sock Connected client socket descriptor.
 * @return 0 on successful transmission, or -1 if writing to `sock` fails.
 */
static int send_ok(int socket){
    return send_all_bytes(socket, "OK|", 3);
}

/**
 * @brief Sends a formatted two-digit protocol error response (`ER|<code>|`) to the client.
 *
 * Formats `code` as a zero-padded two-digit integer (`%02d`) inside the `ER|xx|`
 * wire frame (e.g., `ER|01|`, `ER|11|`, `ER|14|`) with no trailing newline and
 * transmits it via `send_all_bytes`.
 *
 * @param[in] sock Connected client socket descriptor.
 * @param[in] code Numeric protocol error code to send (e.g., 1, 11, 12, 13, 14).
 * @return 0 on successful transmission, or -1 if writing to `sock` fails.
 */
static int send_error(int socket, int errorCode){
    char message[16];
    int len = snprintf(message, sizeof(message), "ER|%02d|", errorCode);
    if(len < 0){
        return -1;
    }
    return send_all_bytes(socket, message, (size_t)len);
}

/**
 * @brief Sends a binary-safe protocol text payload (`TX|<len>|<body>|`) to the client.
 *
 * Formats and writes the `TX|<len>|` header, streams `len` raw bytes from `body`
 * (preserving embedded null bytes and pipe characters), and appends the closing `|`
 * delimiter with no trailing newline.
 *
 * @param[in] sock Connected client socket descriptor.
 * @param[in] body Pointer to the payload bytes to transmit (may be `NULL` if `len` is 0).
 * @param[in] len  Exact byte length of `body` to include in the frame header and payload.
 * @return 0 on successful transmission, or -1 if formatting or writing to `sock` fails.
 */
static int send_text(int socket, const char *body, size_t bodyLen){
    char header[64];
    int headerLen = snprintf(header, sizeof(header), "TX|%zu|", bodyLen);
    if(headerLen < 0){
        return -1;
    }

    if(send_all_bytes(socket, header, (size_t)headerLen) < 0){
        return -1;
    }

    if(bodyLen > 0 && send_all_bytes(socket, body, bodyLen) < 0){
        return -1;
    }

    return send_all_bytes(socket, "|", 1);
}

/**
 * @brief Executes a single parsed protocol command and sends the response to the client.
 *
 * Dispatches `req` according to `req->type` (`CMD_OP`, `CMD_CL`, `CMD_RE`, `CMD_WR`,
 * `CMD_LI`, or `CMD_INVALID`), updating the client's open-file list (`clientFiles`)
 * and the shared global file lock table (`table`) as needed, and writes the
 * formatted protocol reply (`OK|`, `TX|<len>|<body>|`, or `ER|<code>|`) to
 * `clientSocket`. Protocol-level errors (such as missing files, closed descriptors,
 * mode mismatches, or lock conflicts) are transmitted as `ER|<code>|` responses
 * rather than returning a failure status.
 *
 * @param[in]     clientSocket Connected client socket descriptor to write the response to.
 * @param[in]     req          Pointer to the parsed `network_request` to execute.
 * @param[in,out] clientFiles  Pointer to the client's `arraylist_t` of open `client_file_t *` entries.
 * @param[in,out] table        Pointer to the shared mutex-protected global file table.
 * @param[in]     dirFd        Open file descriptor for the server's root target directory.
 * @return 0 on successful transmission of the protocol response (including `ER|<code>|`),
 *         or -1 if writing to `clientSocket` fails (indicating client disconnect).
 */
static int execute_command(int clientSocket, network_request *req, arraylist_t *clientFiles, global_file_table_t *table, int dirFd){
    switch(req->type){

        case CMD_INVALID:
            return send_error(clientSocket, req->error_code);

        case CMD_OP: {
            int error = 0;
            if(client_open_file(clientFiles, table, dirFd, req->fd, req->filename, req->mode, &error) < 0){
                return send_error(clientSocket, error);
            }
            return send_ok(clientSocket);
        }

        case CMD_CL: {
            int error = 0;
            if(client_close_file(clientFiles, table, req->fd, &error) < 0){
                return send_error(clientSocket, error);
            }
            return send_ok(clientSocket);
        }

        case CMD_RE: {
            client_file_t *cf = client_find_file(clientFiles, req->fd, NULL);
            if(!cf || cf->mode != 'R'){
                return send_error(clientSocket, 12);
            }

            if(req->byte_count == 0){
                return send_text(clientSocket, "", 0);
            }

            char *readBuf = malloc(req->byte_count);
            if(!readBuf){
                return send_error(clientSocket, 0);
            }

            ssize_t nread;
            do{
                nread = read(cf->os_fd, readBuf, req->byte_count);
            } while(nread < 0 && errno == EINTR);

            if(nread < 0){
                free(readBuf);
                return send_error(clientSocket, 10);
            }

            int result = send_text(clientSocket, readBuf, (size_t)nread);
            free(readBuf);
            return result;
        }

        case CMD_WR: {
            client_file_t *cf = client_find_file(clientFiles, req->fd, NULL);
            if(!cf || cf->mode != 'W'){
                return send_error(clientSocket, 12);
            }

            size_t totalWrittenBytes = 0;
            while(totalWrittenBytes < req->byte_count){
                ssize_t nwritten = write(cf->os_fd, req->bytes + totalWrittenBytes, req->byte_count - totalWrittenBytes);

                if(nwritten < 0){
                    if(errno == EINTR){
                        continue;
                    }
                    return send_error(clientSocket, 10);
                }
                if(nwritten == 0){
                    return send_error(clientSocket, 10);
                }
                totalWrittenBytes += (size_t)nwritten;
            }
            return send_ok(clientSocket);
        }

        case CMD_LI: {
            int dupFd = dup(dirFd);
            if(dupFd < 0){
                return send_error(clientSocket, 10);
            }

            DIR *dir = fdopendir(dupFd);
            if(!dir){
                close(dupFd);
                return send_error(clientSocket, 10);
            }
            rewinddir(dir);

            size_t capacity = 256;
            size_t len = 0;
            char *body = malloc(capacity);
            if(!body){
                closedir(dir);
                return send_error(clientSocket, 0);
            }

            struct dirent *ent;
            errno = 0;

            while((ent = readdir(dir)) != NULL){
                if(strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0){
                    continue;
                }

                struct stat st;
                if(fstatat(dirFd, ent->d_name, &st, 0) < 0 || !S_ISREG(st.st_mode)){
                    continue;
                }

                char status = global_get_status(table, ent->d_name);
                size_t nameLen = strlen(ent->d_name);
                size_t lineLen = nameLen + 3;

                if(len + lineLen > capacity){
                    while (len + lineLen > capacity){
                        capacity *= 2;
                    }

                    char *temp = realloc(body, capacity);
                    if(!temp){
                        free(body);
                        closedir(dir);
                        return send_error(clientSocket, 0);
                    }
                    body = temp;
                }

                body[len++] = status;
                body[len++] = ' ';
                memcpy(body + len, ent->d_name, nameLen);
                len += nameLen;
                body[len++] = '\n';

            }

            if(errno != 0){
                free(body);
                closedir(dir);
                return send_error(clientSocket, 10);
            }

            closedir(dir);
            int result = send_text(clientSocket, body, len);
            free(body);
            return result;
        }
    }

    return send_error(clientSocket, 0);
}

/**
 * @brief Thread worker routine that handles a single connected client session.
 *
 * Unpacks and frees the heap-allocated `client_arguments_t` context, initializes the
 * client's per-session open-file list (`clientFiles`) and dynamic receive buffer, and
 * reads incoming bytes from `client_socket` in a loop. Complete protocol frames are
 * extracted via `parse_one_command` and dispatched to `execute_command`. If the client
 * disconnects with trailing unparsed bytes, sends `ER|01|`. Upon exit (normal EOF,
 * socket error, or memory allocation failure), closes all open files and releases all
 * global locks held by this client via `client_cleanup_all`, frees the receive buffer,
 * and closes `client_socket`.
 *
 * @param[in] arg Pointer to a heap-allocated `client_arguments_t` structure containing
 *                `client_socket`, `table`, and `dir_fd` (ownership transferred to this thread).
 * @return Always returns `NULL` upon thread termination.
 */
static void *client_thread(void *arg){
    client_arguments_t *clientArgs = (client_arguments_t *) arg;
    int clientSocket = clientArgs->client_socket;
    global_file_table_t *table = clientArgs->table;
    int dirFd = clientArgs->dir_fd;
    free(clientArgs);

    arraylist_t clientFiles;
    if(al_init(&clientFiles, 8) < 0){
        close(clientSocket);
        return NULL;
    }

    size_t capacity = 1024;
    size_t len = 0;
    char *buf = malloc(capacity);
    if(!buf){
        al_destroy(&clientFiles);
        close(clientSocket);
        return NULL;
    }

    char textBuffer[1024];
    int connectionIntact = 1;

    while(connectionIntact){
        ssize_t nread = read(clientSocket, textBuffer, sizeof(textBuffer));
        if(nread < 0){
            if(errno == EINTR){
                continue;
            }
            break;
        }

        if(nread == 0){
            if(len > 0){
                send_error(clientSocket, 1);
            }
            break;
        }

        if(len + (size_t)nread > capacity){
            while(len + (size_t)nread > capacity){
                capacity *= 2;
            }
            char *tmp = realloc(buf, capacity);
            if(!tmp){
                send_error(clientSocket, 0);
                break;
            }
            buf = tmp;
        }

        memcpy(buf + len, textBuffer, (size_t)nread);
        len += (size_t)nread;

        size_t consumed = 0;
        network_request *req = NULL;

        while((req = parse_one_command(buf, len, &consumed)) != NULL){
            int executionResult = execute_command(clientSocket, req, &clientFiles, table, dirFd);
            free_request(req);

            memmove(buf, buf + consumed, len - consumed);
            len -= consumed;

            if(executionResult < 0){
                connectionIntact = 0;
                break;
            }
        }
    }
    client_cleanup_all(&clientFiles, table);
    free(buf);
    close(clientSocket);
    return NULL;
}

int main(int argc, char **argv){
    
    if(argc != 3){
        perror("argument count invalid");
        return EXIT_FAILURE;
    }

    signal(SIGPIPE, SIG_IGN);

    int dirFd = open(argv[2], O_RDONLY | O_DIRECTORY);
    if(dirFd < 0){
        perror("open directory unopened currently");
        return EXIT_FAILURE;
    }

    global_file_table_t table;
    if(global_table_init(&table) < 0){
        fprintf(stderr, "Failed to initialize global file table\n");
        close(dirFd);
        return EXIT_FAILURE;
    }

    int listening = open_listener(argv[1], 128);
    if(listening < 0){
        
        global_table_destroy(&table);
        close(dirFd);
        return EXIT_FAILURE;
    }

    while(1){
        struct sockaddr_storage remoteAddress;
        socklen_t addressLen = sizeof(remoteAddress);
        int clientSocket = accept(listening, (struct sockaddr *)&remoteAddress, &addressLen);
        if(clientSocket < 0){
            if(errno == EINTR){
                continue;
            }
            perror("accept issue");
            continue;
        }

        client_arguments_t *clientArgs = malloc(sizeof(client_arguments_t));
        if(!clientArgs){
            close(clientSocket);
            continue;
        }
        clientArgs->client_socket = clientSocket;
        clientArgs->table = &table;
        clientArgs->dir_fd = dirFd;

        pthread_t threadID;
        if(pthread_create(&threadID, NULL, client_thread, clientArgs) != 0){
            perror("pthread creation issue");
            free(clientArgs);
            close(clientSocket);
            continue;
        }
        pthread_detach(threadID);
    }

    close(listening);
    global_table_destroy(&table);
    close(dirFd);
    return EXIT_SUCCESS;
}