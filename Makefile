CC = gcc
CFLAGS = -Wall -Wextra -g
THREADFLAGS = -pthread

all: central estafeta gerador

debug: CFLAGS += -DDEBUG -g
debug: all

central: central.c central.h common.h
		$(CC) $(CFLAGS) $(THREADFLAGS) central.c -o central

estafeta: estafeta.c estafeta.h common.h
		$(CC) $(CFLAGS) $(THREADFLAGS) estafeta.c -o estafeta

gerador: gerador.c gerador.h common.h
		$(CC) $(CFLAGS) gerador.c -o gerador

clean:
		rm -f central estafeta gerador *.o ./central.lock /tmp/estafeta_*