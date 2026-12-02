CC = gcc
CFLAGS = -g -std=c99 -Wall -fsanitize=address,undefined

.PHONY: all clean

all: send recv recvf sendrecv echof recvt echot

clean:
	rm -rf send recv recvf sendrecv echof echot recvt *.o

send: send.o network.o
	$(CC) $(CFLAGS) $^ -o $@

recv: recv.o network.o
	$(CC) $(CFLAGS) $^ -o $@

recvf: recvf.o network.o
	$(CC) $(CFLAGS) $^ -o $@

sendrecv: sendrecv.o network.o
	$(CC) $(CFLAGS) $^ -o $@

echof: echof.o network.o
	$(CC) $(CFLAGS) $^ -o $@

recvt: recvt.o networkt.o
	$(CC) $(CFLAGS) -pthread $^ -o $@

echot: echot.o networkt.o
	$(CC) $(CFLAGS) -pthread $^ -o $@

recvt.o: recvt.c network.h
	$(CC) $(CFLAGS) -pthread -c $< -o $@

echot.o: echot.c network.h
	$(CC) $(CFLAGS) -pthread -c $< -o $@

networkt.o: network.c network.o
	$(CC) $(CFLAGS) -pthread -c $< -o $@

send.o: network.h
recv.o: network.h
recvf.o: network.h
network.o: network.h
