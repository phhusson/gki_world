#include <errno.h>
#include <fcntl.h>
#include <linux/tee.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define TCI_SIZE 0xa10

int main(void)
{
	int fd, shm_fd;
	struct tee_ioctl_version_data vers = {0};
	struct tee_ioctl_shm_alloc_data shm = { .size = TCI_SIZE };
	struct tee_ioctl_buf_data buf;
	uint8_t *tci;
	uint8_t open_buf[sizeof(struct tee_ioctl_open_session_arg)];
	struct tee_ioctl_open_session_arg *open_arg = (void *)open_buf;
	uint8_t inv_buf[sizeof(struct tee_ioctl_invoke_arg) + sizeof(struct tee_ioctl_param)];
	struct tee_ioctl_invoke_arg *inv_arg = (void *)inv_buf;
	struct tee_ioctl_close_session_arg close_arg = {0};

	fd = open("/dev/tee0", O_RDWR);
	if (fd < 0) {
		perror("open /dev/tee0");
		return 1;
	}

	if (ioctl(fd, TEE_IOC_VERSION, &vers) < 0) {
		perror("TEE_IOC_VERSION");
		return 1;
	}
	printf("TEE version: impl_id=%u impl_caps=0x%x gen_caps=0x%x\n",
	       vers.impl_id, vers.impl_caps, vers.gen_caps);

	shm_fd = ioctl(fd, TEE_IOC_SHM_ALLOC, &shm);
	if (shm_fd < 0) {
		perror("TEE_IOC_SHM_ALLOC");
		return 1;
	}
	printf("SHM alloc: fd=%d id=%d size=%llu flags=0x%x\n",
	       shm_fd, shm.id, (unsigned long long)shm.size, shm.flags);

	tci = mmap(NULL, shm.size, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
	if (tci == MAP_FAILED) {
		perror("mmap shm");
		return 1;
	}

	memset(open_buf, 0, sizeof(open_buf));
	/* 00000000-0000-0000-0000-00575644524d */
	open_arg->uuid[11] = 'W';
	open_arg->uuid[12] = 'V';
	open_arg->uuid[13] = 'D';
	open_arg->uuid[14] = 'R';
	open_arg->uuid[15] = 'M';
	open_arg->clnt_login = TEE_IOCTL_LOGIN_PUBLIC;
	buf.buf_ptr = (uintptr_t)open_arg;
	buf.buf_len = sizeof(open_buf);

	if (ioctl(fd, TEE_IOC_OPEN_SESSION, &buf) < 0) {
		perror("TEE_IOC_OPEN_SESSION");
		return 1;
	}
	printf("OPEN_SESSION: session=%u ret=0x%x origin=0x%x\n",
	       open_arg->session, open_arg->ret, open_arg->ret_origin);
	if (open_arg->ret)
		return 1;

	memset(tci, 0, TCI_SIZE);
	*(uint32_t *)tci = 0x1000;

	memset(inv_buf, 0, sizeof(inv_buf));
	inv_arg->func = 0x1000;
	inv_arg->session = open_arg->session;
	inv_arg->num_params = 1;
	inv_arg->params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT;
	inv_arg->params[0].a = 0;
	inv_arg->params[0].b = TCI_SIZE;
	inv_arg->params[0].c = shm.id;
	buf.buf_ptr = (uintptr_t)inv_arg;
	buf.buf_len = sizeof(inv_buf);

	if (ioctl(fd, TEE_IOC_INVOKE, &buf) < 0) {
		perror("TEE_IOC_INVOKE");
		return 1;
	}
	printf("INVOKE(0x1000): ret=0x%x origin=0x%x tci_resp=0x%x tci_rc=0x%x\n",
	       inv_arg->ret, inv_arg->ret_origin,
	       *(uint32_t *)tci, *(uint32_t *)(tci + 4));

	close_arg.session = open_arg->session;
	if (ioctl(fd, TEE_IOC_CLOSE_SESSION, &close_arg) < 0) {
		perror("TEE_IOC_CLOSE_SESSION");
		return 1;
	}
	printf("CLOSE_SESSION ok!\n");

	munmap(tci, shm.size);
	close(shm_fd);
	close(fd);
	return 0;
}
