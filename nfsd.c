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

int global_table_init (global_file_table_t *table) {
    if (al_init(&table->entries, 16) == -1) return -1;
    if (pthread_mutex_init(&table->lock, NULL) != 0) {
        al_destroy(&table->entries);
        return -1;
    }

    return 0;
}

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

void free_request(network_request *req) {
    if (!req) return;
    free(req->filename);
    free(req->bytes);
    free(req);
}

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

static int send_ok(int socket){
    return send_all_bytes(socket, "OK|", 3);
}

static int send_error(int socket, int errorCode){
    char message[16];
    int len = snprintf(message, sizeof(message), "ER|%02d|", errorCode);
    if(len < 0){
        return -1;
    }
    return send_all_bytes(socket, message, (size_t)len);
}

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