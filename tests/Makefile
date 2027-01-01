# Run "make" for the unit test, "make e2e" for the end-to-end tests (about 3 minutes).
# The latter need root on Linux, as the server enables ip_forward.

CC ?= gcc
CFLAGS += -Wall -g -O1 -I/opt/local/include
LDFLAGS += -L/opt/local/lib
SRC = ../src
OBJS = $(SRC)/client.c $(SRC)/server.c $(SRC)/library.c $(SRC)/fec.c $(SRC)/client_route.c
HEADERS = $(wildcard $(SRC)/*.h)

unit: fec_test
	./fec_test

fec_test: fec_test.c $(SRC)/fec.c $(HEADERS)
	$(CC) $(CFLAGS) -o $@ fec_test.c $(SRC)/fec.c

fec_e2e: fec_e2e.c $(SRC)/minivtun.c $(OBJS) $(HEADERS)
	$(CC) $(CFLAGS) -Dmain=minivtun_main -c -o minivtun_main.o $(SRC)/minivtun.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ fec_e2e.c minivtun_main.o $(OBJS) -lcrypto

# 1. The loss from the client rises to 15% and falls again. FEC is switched on and off.
# 2. 15% loss in both directions, with reordering
# 3. A link limited to 170 datagrams/s. FEC makes it worse and is stopped.
e2e: fec_e2e
	./fec_e2e 21000 auto auto 200 0 0 0,15,15,0,0 0 | grep -v Online
	./fec_e2e 21010 on on 200 30 0 15,15 15,15 | grep -v Online
	./fec_e2e 21020 auto off 200 0 170 0,0,0,0 0 | grep -v Online

clean:
	rm -f fec_test fec_e2e minivtun_main.o
	rm -rf *.dSYM

.PHONY: unit e2e clean
