obj-m += am2320_iio.o

KDIR := /lib/modules/$(shell uname -r)/build

all:
	make -C $(KDIR) M=$(PWD) modules

clean:
	make -C $(KDIR) M=$(PWD) clean

dtbo:
	dtc -@ -I dts -O dtb -o am2320.dtbo am2320-overlay.dts
