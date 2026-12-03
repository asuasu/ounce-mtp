TOOLS := mtp-selftest mtp-put mtp-get mtp-ls mtp-rm mtp-proplist
CFLAGS := -O2 -Wall $(shell pkg-config --cflags libmtp)
LDLIBS := $(shell pkg-config --libs libmtp)

all: $(TOOLS)

# Raw USB: libmtp never sends GetObjectPropList to this device.
mtp-proplist: mtp-proplist.c
	$(CC) -O2 -Wall $(shell pkg-config --cflags libusb-1.0) -o $@ $< $(shell pkg-config --libs libusb-1.0)

%: %.c
	$(CC) $(CFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f $(TOOLS)

.PHONY: all clean
