CC      ?= cc
VCP_IMG ?= /home/mytianyi/Projects/efi/备份/partitions/vcp_a.img

.PHONY: all run clean

all: test_vcp_image

test_vcp_image: test_vcp_image.c ../VcpImage.h
	$(CC) -O2 -Wall -Wextra -o $@ $<

run: test_vcp_image
	./test_vcp_image "$(VCP_IMG)"

clean:
	rm -f test_vcp_image
