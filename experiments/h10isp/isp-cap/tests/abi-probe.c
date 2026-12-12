// Prints what `isp-cap abi` hardcodes, from the host's <linux/videodev2.h>,
// so a diff catches any uapi layout mistake (LP64: same on x86_64 and arm64).
#include <linux/videodev2.h>
#include <stdio.h>

int main(void) {
    printf("v4l2_capability %zu\n", sizeof(struct v4l2_capability));
    printf("v4l2_fmtdesc %zu\n", sizeof(struct v4l2_fmtdesc));
    printf("v4l2_format %zu\n", sizeof(struct v4l2_format));
    printf("v4l2_frmsizeenum %zu\n", sizeof(struct v4l2_frmsizeenum));
    printf("v4l2_requestbuffers %zu\n", sizeof(struct v4l2_requestbuffers));
    printf("v4l2_buffer %zu\n", sizeof(struct v4l2_buffer));
    printf("VIDIOC_QUERYCAP %#lx\n", (unsigned long)VIDIOC_QUERYCAP);
    printf("VIDIOC_ENUM_FMT %#lx\n", (unsigned long)VIDIOC_ENUM_FMT);
    printf("VIDIOC_G_FMT %#lx\n", (unsigned long)VIDIOC_G_FMT);
    printf("VIDIOC_S_FMT %#lx\n", (unsigned long)VIDIOC_S_FMT);
    printf("VIDIOC_REQBUFS %#lx\n", (unsigned long)VIDIOC_REQBUFS);
    printf("VIDIOC_QUERYBUF %#lx\n", (unsigned long)VIDIOC_QUERYBUF);
    printf("VIDIOC_QBUF %#lx\n", (unsigned long)VIDIOC_QBUF);
    printf("VIDIOC_DQBUF %#lx\n", (unsigned long)VIDIOC_DQBUF);
    printf("VIDIOC_STREAMON %#lx\n", (unsigned long)VIDIOC_STREAMON);
    printf("VIDIOC_STREAMOFF %#lx\n", (unsigned long)VIDIOC_STREAMOFF);
    printf("VIDIOC_ENUM_FRAMESIZES %#lx\n", (unsigned long)VIDIOC_ENUM_FRAMESIZES);
    return 0;
}
