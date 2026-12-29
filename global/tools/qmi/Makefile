CC ?= aarch64-linux-gnu-gcc
CFLAGS ?= -static -O2 -Wall

PROGS = qmi_deep qmi_pdc_uim qmi_reg qmi_ind qmi_scan mkrmnet qmi_ipa_exp raw_sniff

all: $(PROGS)

%: %.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f $(PROGS)
