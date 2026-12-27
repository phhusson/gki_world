/* 7.2 stub: only the ISP thermal states are used by FIMC-IS. */
#ifndef __STUB_TMU_H
#define __STUB_TMU_H
enum {
	ISP_NORMAL = 0,
	ISP_COLD,
	ISP_THROTTLING,
	ISP_THROTTLING1,
	ISP_THROTTLING2,
	ISP_THROTTLING3,
	ISP_THROTTLING4,
	ISP_TRIPPING,
};
#endif
