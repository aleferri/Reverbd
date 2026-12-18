/*
 *   Copyright (C) 2026  b43-tools contributors
 *
 *   This program is free software; you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License version 2
 *   as published by the Free Software Foundation.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 */

/*
 * Revèrbd's guest agent: runs the commands the air posts in the board's
 * mailbox (b43-tools' interpreter/airport.py, BAR0 0x3F40), one at a time
 * through /bin/sh, and hands back what they print and their exit status.
 *
 *   agent BAR [POLL_US]          BAR: the board's sysfs resource0
 *   agent /dev/mem ADDR [POLL_US]   the BAR at physical ADDR (linux 2.4)
 *
 * POLL_US (default 1000) is the guest's virtual time between two looks at
 * the mailbox: a command reaches the guest at the first look after its time.
 * Static, for each host's libc: gcc -static -Os -o agent agent.c
 */

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define MBOX_SEQ	0x3f40
#define MBOX_DATA	0x3f44
#define MBOX_ACK	0x3f48
#define MBOX_DONE	0x3f4c
#define MBOX_OUT	0x3f50
#define BAR_SIZE	0x4000
#define CMD_MAX		4096

static volatile uint32_t *bar;

static uint32_t rd(unsigned off)
{
	return bar[off / 4];
}

static void wr(unsigned off, uint32_t val)
{
	bar[off / 4] = val;
}

static void out(const char *s, size_t n)
{
	size_t i;

	for (i = 0; i < n; i += 4) {
		uint32_t w = 0;

		memcpy(&w, s + i, n - i < 4 ? n - i : 4);
		wr(MBOX_OUT, w);
	}
}

static void run(uint32_t seq)
{
	char cmd[CMD_MAX + 16], line[256];
	size_t n = 0;
	FILE *p;
	int status;

	while (n < CMD_MAX) {
		uint32_t w = rd(MBOX_DATA);

		memcpy(cmd + n, &w, 4);
		n += 4;
		if (!(w & 0xff000000) || !(w & 0xff0000) || !(w & 0xff00) || !(w & 0xff))
			break;
	}
	cmd[n] = 0;
	wr(MBOX_ACK, seq);
	strcat(cmd, " 2>&1");
	p = popen(cmd, "r");
	if (!p) {
		wr(MBOX_DONE, seq << 8 | 127);
		return;
	}
	while (fgets(line, sizeof(line), p))
		out(line, strlen(line));
	status = pclose(p);
	status = WIFEXITED(status) ? WEXITSTATUS(status) : 128;
	wr(MBOX_DONE, seq << 8 | (status & 0xff));
}

int main(int argc, char **argv)
{
	unsigned long base = 0;
	unsigned poll = 1000;
	int fd, devmem;

	if (argc < 2) {
		fprintf(stderr, "usage: agent BAR [POLL_US] | agent /dev/mem ADDR [POLL_US]\n");
		return 2;
	}
	devmem = !strcmp(argv[1], "/dev/mem");
	if (devmem) {
		if (argc < 3)
			return 2;
		base = strtoul(argv[2], NULL, 0);
	}
	if (argc > 2 + devmem)
		poll = strtoul(argv[2 + devmem], NULL, 0);
	fd = open(argv[1], O_RDWR | O_SYNC);
	if (fd < 0) {
		perror(argv[1]);
		return 1;
	}
	bar = mmap(NULL, BAR_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, base);
	if (bar == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	for (;;) {
		uint32_t seq = rd(MBOX_SEQ);

		if (seq)
			run(seq);
		else
			usleep(poll);
	}
}
