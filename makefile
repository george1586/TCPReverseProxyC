CC = gcc
CFLAGS = -Wall -Wextra

all: revproxy client1 client2 client3 client4
	@echo "Make worked"

revproxy: revproxy.cpp
	$(CC) $(CFLAGS) revproxy.cpp -o revproxy

client1: client1.cpp
	$(CC) $(CFLAGS) client1.cpp -o client1

client2: client2.cpp
	$(CC) $(CFLAGS) client2.cpp -o client2

client3: client3.cpp
	$(CC) $(CFLAGS) client3.cpp -o client3

client4: client4.cpp
	$(CC) $(CFLAGS) client4.cpp -o client4

clean:
	@echo "removing everything but source"
	rm -f revproxy client1 client2 client3 client4
