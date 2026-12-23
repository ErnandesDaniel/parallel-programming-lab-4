CC = gcc
CFLAGS = -O3 -Wall -Werror -pthread
LDLIBS = -lm

all: lab4

lab4: lab4.c
	$(CC) $(CFLAGS) -o lab4 lab4.c $(LDLIBS)

clean:
	rm -f lab4
