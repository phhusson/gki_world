#include <fcntl.h>
#include <linux/tee.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define TCI_SIZE 0xa10

static int invoke_cmd(int fd, uint32_t session, int shm_id, uint8_t *tci, uint32_t cmd,
		      uint32_t *tci_resp, uint32_t *tci_rc)
{
	uint8_t inv_buf[sizeof(struct tee_ioctl_invoke_arg) + sizeof(struct tee_ioctl_param)];
	struct tee_ioctl_invoke_arg *inv_arg = (void *)inv_buf;
	struct tee_ioctl_buf_data buf;

	memset(tci, 0, TCI_SIZE);
	*(uint32_t *)tci = cmd;

	memset(inv_buf, 0, sizeof(inv_buf));
	inv_arg->func = cmd;
	inv_arg->session = session;
	inv_arg->num_params = 1;
	inv_arg->params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT;
	inv_arg->params[0].a = 0;
	inv_arg->params[0].b = TCI_SIZE;
	inv_arg->params[0].c = shm_id;
	buf.buf_ptr = (uintptr_t)inv_arg;
	buf.buf_len = sizeof(inv_buf);

	if (ioctl(fd, TEE_IOC_INVOKE, &buf) < 0) {
		perror("TEE_IOC_INVOKE");
		return -1;
	}
	*tci_resp = *(uint32_t *)tci;
	*tci_rc = *(uint32_t *)(tci + 4);
	printf("CMD 0x%x: tee_ret=0x%x origin=0x%x tci_resp=0x%x tci_rc=0x%x\n",
	       cmd, inv_arg->ret, inv_arg->ret_origin, *tci_resp, *tci_rc);
	return inv_arg->ret ? -1 : 0;
}

int main(int argc, char **argv)
{
	int fd, shm_fd;
	struct tee_ioctl_shm_alloc_data shm = { .size = TCI_SIZE };
	struct tee_ioctl_buf_data buf;
	uint8_t *tci;
	uint8_t open_buf[sizeof(struct tee_ioctl_open_session_arg)];
	struct tee_ioctl_open_session_arg *open_arg = (void *)open_buf;
	struct tee_ioctl_close_session_arg close_arg = {0};
	uint32_t resp = 0, rc = 0;

	fd = open("/dev/tee0", O_RDWR);
	if (fd < 0) {
		perror("open /dev/tee0");
		return 1;
	}
	shm_fd = ioctl(fd, TEE_IOC_SHM_ALLOC, &shm);
	if (shm_fd < 0) {
		perror("TEE_IOC_SHM_ALLOC");
		return 1;
	}
	tci = mmap(NULL, shm.size, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
	if (tci == MAP_FAILED) {
		perror("mmap");
		return 1;
	}

	memset(open_buf, 0, sizeof(open_buf));
	open_arg->uuid[11] = 'W';
	open_arg->uuid[12] = 'V';
	open_arg->uuid[13] = 'D';
	open_arg->uuid[14] = 'R';
	open_arg->uuid[15] = 'M';
	open_arg->clnt_login = TEE_IOCTL_LOGIN_PUBLIC;
	buf.buf_ptr = (uintptr_t)open_arg;
	buf.buf_len = sizeof(open_buf);
	if (ioctl(fd, TEE_IOC_OPEN_SESSION, &buf) < 0 || open_arg->ret) {
		fprintf(stderr, "OPEN_SESSION failed: ret=0x%x\n", open_arg->ret);
		return 1;
	}

	invoke_cmd(fd, open_arg->session, shm.id, tci, 0x1000, &resp, &rc);

	if (argc > 1) {
		uint8_t kb[0xa8];
		int kfd = open(argv[1], O_RDONLY);
		ssize_t n;

		if (kfd < 0) {
			perror("open keybox");
			return 1;
		}
		n = read(kfd, kb, sizeof(kb));
		close(kfd);
		if (n != (ssize_t)sizeof(kb)) {
			fprintf(stderr, "short keybox read: %zd\n", n);
			return 1;
		}

		uint8_t inv_buf[sizeof(struct tee_ioctl_invoke_arg) + sizeof(struct tee_ioctl_param)];
		struct tee_ioctl_invoke_arg *inv_arg = (void *)inv_buf;

		memset(tci, 0, TCI_SIZE);
		*(uint32_t *)tci = 0x1002;
		*(uint32_t *)(tci + 4) = 0xa8;
		memcpy(tci + 0x0c, kb, sizeof(kb));

		memset(inv_buf, 0, sizeof(inv_buf));
		inv_arg->func = 0x1002;
		inv_arg->session = open_arg->session;
		inv_arg->num_params = 1;
		inv_arg->params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT;
		inv_arg->params[0].a = 0;
		inv_arg->params[0].b = TCI_SIZE;
		inv_arg->params[0].c = shm.id;
		buf.buf_ptr = (uintptr_t)inv_arg;
		buf.buf_len = sizeof(inv_buf);
		if (ioctl(fd, TEE_IOC_INVOKE, &buf) < 0) {
			perror("TEE_IOC_INVOKE(0x1002)");
			return 1;
		}
		printf("CMD 0x1002: tee_ret=0x%x origin=0x%x tci_resp=0x%x tci_rc=0x%x\n",
		       inv_arg->ret, inv_arg->ret_origin,
		       *(uint32_t *)tci, *(uint32_t *)(tci + 4));
		memset(kb, 0, sizeof(kb));
	}

	invoke_cmd(fd, open_arg->session, shm.id, tci, 0x1004, &resp, &rc);
	invoke_cmd(fd, open_arg->session, shm.id, tci, 0x1001, &resp, &rc);

	close_arg.session = open_arg->session;
	ioctl(fd, TEE_IOC_CLOSE_SESSION, &close_arg);
	munmap(tci, shm.size);
	close(shm_fd);
	close(fd);
	return 0;
}
