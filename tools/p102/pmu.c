/* pmu r REG [N] | pmu w REG VAL  -- PMU (0x3c on /dev/i2c-0) 8-bit registers via i2c-dev. */
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#define I2C_SLAVE_FORCE 0x0706
int main(int argc, char **argv)
{
	int fd = open("/dev/i2c-0", O_RDWR);
	unsigned reg, val, n = 1, i;
	unsigned char b[2];

	if (fd < 0 || argc < 3 || ioctl(fd, I2C_SLAVE_FORCE, 0x3c) < 0) { perror("pmu"); return 1; }
	reg = strtoul(argv[2], 0, 0);
	if (argv[1][0] == 'w' && argc > 3) {
		b[0] = reg; b[1] = strtoul(argv[3], 0, 0);
		if (write(fd, b, 2) != 2) { perror("write"); return 1; }
		return 0;
	}
	if (argc > 3) n = strtoul(argv[3], 0, 0);
	for (i = 0; i < n; i++) {
		b[0] = reg + i;
		if (write(fd, b, 1) != 1 || read(fd, b, 1) != 1) { perror("read"); return 1; }
		val = b[0];
		printf("%02x: %02x\n", reg + i, val);
	}
	return 0;
}
