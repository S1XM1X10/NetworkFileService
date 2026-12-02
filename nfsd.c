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
#include <ctype.h>
#include <limits.h>
#include "arraylist.h"
#include "network.h"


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
