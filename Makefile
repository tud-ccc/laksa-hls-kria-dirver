obj-m += laksa.o

KDIR    := /lib/modules/$(shell uname -r)/build
PWD     := $(shell pwd)
MODDIR  := /lib/modules/$(shell uname -r)/extra

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

install: all
	cp laksa.ko $(MODDIR)/laksa.ko
	cp laksa.h /usr/local/include/laksa.h
	depmod -a
	echo laksa | tee /etc/modules-load.d/laksa.conf
	modprobe laksa
	lsmod | grep laksa

uninstall:
	modprobe -r laksa
	rm -f $(MODDIR)/laksa.ko
	rm -f /usr/local/include/laksa.h
	rm -f /etc/modules-load.d/laksa.conf
	depmod -a
	@echo "laksa uninstalled"

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
