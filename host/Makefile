TOOLS := mtp-selftest mtp-put mtp-get mtp-ls mtp-rm
CFLAGS := -O2 -Wall $(shell pkg-config --cflags libmtp)
LDLIBS := $(shell pkg-config --libs libmtp)

all: $(TOOLS)

%: %.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f $(TOOLS)

.PHONY: all clean
