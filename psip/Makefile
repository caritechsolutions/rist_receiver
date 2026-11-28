CFLAGS ?= -O2 -Wall -Wextra
psipgen: psipgen.c
	$(CC) $(CFLAGS) -o $@ $<
install: psipgen
	install -m 755 psipgen /usr/local/bin/psipgen
clean:
	rm -f psipgen
