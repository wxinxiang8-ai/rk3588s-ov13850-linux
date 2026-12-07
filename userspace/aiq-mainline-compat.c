/* Process-local RKAIQ 5.0 / mainline media topology adapter.
 * The kernel graph is left intact. The ISP's existing CIF bridge is exposed
 * to this process as its physical upstream sensor, using that sensor's real
 * dev_t. Only the explicitly checked single OV13850 -> CIF -> ISP path is
 * supported. This is an experimental userspace adapter, not a kernel ABI.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/media.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <rk-camera-module.h>

static int (*next_ioctl)(int, unsigned long, ...);
static dev_t isp_media_dev, sensor_dev;
static unsigned int bridge_id;
static struct media_entity_desc sensor_entity;
static char cif_media_path[40], isp_media_path[40];
static int ready;
static _Atomic unsigned int reported[256];

static int raw_ioctl(int fd, unsigned long req, void *arg)
{
    return next_ioctl(fd, req, arg);
}

static int linked(int fd, unsigned int source, unsigned int sink)
{
    struct media_entity_desc ent = {.id = source};
    if (!source || !sink || raw_ioctl(fd, MEDIA_IOC_ENUM_ENTITIES, &ent)) return 0;
    struct media_pad_desc *pads = calloc(ent.pads, sizeof(*pads));
    struct media_link_desc *links = calloc(ent.links, sizeof(*links));
    struct media_links_enum e = {.entity = source, .pads = pads, .links = links};
    int found = 0;
    if (pads && links && !raw_ioctl(fd, MEDIA_IOC_ENUM_LINKS, &e))
        for (unsigned int i = 0; i < ent.links; ++i)
            if (links[i].source.entity == source && links[i].sink.entity == sink &&
                (links[i].flags & MEDIA_LNK_FL_ENABLED)) found = 1;
    free(pads); free(links);
    return found;
}

static int get_control(int fd, unsigned int id, long long *value)
{
    struct v4l2_ext_control c = {.id = id};
    struct v4l2_ext_controls cs = {.count = 1, .controls = &c};
    int r = raw_ioctl(fd, VIDIOC_G_EXT_CTRLS, &cs);
    if (!r) *value = id == V4L2_CID_PIXEL_RATE ? c.value64 : c.value;
    return r;
}

static int frame_interval(int fd, struct v4l2_fract *interval)
{
    struct v4l2_subdev_format f = {.which = V4L2_SUBDEV_FORMAT_ACTIVE};
    long long pixel_rate, hblank, vblank;
    if (raw_ioctl(fd, VIDIOC_SUBDEV_G_FMT, &f) ||
        get_control(fd, V4L2_CID_PIXEL_RATE, &pixel_rate) ||
        get_control(fd, V4L2_CID_HBLANK, &hblank) ||
        get_control(fd, V4L2_CID_VBLANK, &vblank) || pixel_rate <= 0) return -1;
    unsigned long long num = (f.format.width + hblank) * (f.format.height + vblank);
    unsigned long long den = pixel_rate, a = num, b = den;
    while (b) { unsigned long long rem = a % b; a = b; b = rem; }
    if (!a || num / a > 0xffffffffULL || den / a > 0xffffffffULL) return -1;
    interval->numerator = num / a;
    interval->denominator = den / a;
    return 0;
}

__attribute__((constructor)) static void discover(void)
{
    next_ioctl = dlsym(RTLD_NEXT, "ioctl");
    unsigned int sensor_count = 0, bridge_count = 0;
    int cif_ok = 0, isp_ok = 0;
    for (unsigned int i = 0; i < 16; ++i) {
        char path[40];
        snprintf(path, sizeof(path), "/dev/media%u", i);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        struct media_device_info info = {0};
        struct stat st;
        if (raw_ioctl(fd, MEDIA_IOC_DEVICE_INFO, &info) || fstat(fd, &st)) {
            close(fd); continue;
        }
        unsigned int sensor_id = 0, csi_id = 0, cif_id = 0, isp_id = 0;
        struct media_entity_desc ent = {.id = MEDIA_ENT_ID_FLAG_NEXT};
        while (!raw_ioctl(fd, MEDIA_IOC_ENUM_ENTITIES, &ent)) {
            if (!strcmp(info.model, "rockchip-cif")) {
                if (ent.type == MEDIA_ENT_T_V4L2_SUBDEV_SENSOR &&
                    !strncmp(ent.name, "ov13850 ", 8)) {
                    sensor_entity = ent;
                    snprintf(cif_media_path, sizeof(cif_media_path), "%s", path);
                    sensor_id = ent.id;
                    sensor_dev = makedev(ent.dev.major, ent.dev.minor);
                    ++sensor_count;
                }
                if (!strcmp(ent.name, "rkcif-mipi0")) cif_id = ent.id;
                if (!strcmp(ent.name, "dw-mipi-csi2rx fdd10000.csi")) csi_id = ent.id;
            }
            if (!strcmp(info.model, "rkisp0")) {
                if (!strcmp(ent.name, "rkcif-isp0-0")) {
                    bridge_id = ent.id;
                    isp_media_dev = st.st_rdev;
                    snprintf(isp_media_path, sizeof(isp_media_path), "%s", path);
                    ++bridge_count;
                }
                if (!strcmp(ent.name, "rkisp-isp-subdev")) isp_id = ent.id;
            }
            ent.id |= MEDIA_ENT_ID_FLAG_NEXT;
        }
        if (!strcmp(info.model, "rockchip-cif"))
            cif_ok = linked(fd, sensor_id, csi_id) && linked(fd, csi_id, cif_id);
        if (!strcmp(info.model, "rkisp0")) isp_ok = linked(fd, bridge_id, isp_id);
        close(fd);
    }
    ready = sensor_count == 1 && bridge_count == 1 && cif_ok && isp_ok && sensor_dev;
    fprintf(stderr, "aiq-mainline: %s; sensor=%s dev=%u:%u bridge=%u, rkmodule=%zu\n",
            ready ? "OV13850 topology adapter active" : "unsupported topology; unchanged",
            sensor_entity.name, major(sensor_dev), minor(sensor_dev), bridge_id,
            sizeof(struct rkmodule_inf));
}

int ioctl(int fd, unsigned long req, ...)
{
    va_list ap;
    va_start(ap, req);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (!next_ioctl) next_ioctl = dlsym(RTLD_NEXT, "ioctl");
    struct stat st;
    int kind = ready && !fstat(fd, &st) ?
        (st.st_rdev == isp_media_dev ? 1 : st.st_rdev == sensor_dev ? 2 : 0) : 0;
    int ret = raw_ioctl(fd, req, arg);
    int saved = errno;
    if (kind == 1 && req == MEDIA_IOC_ENUM_ENTITIES && !ret) {
        struct media_entity_desc *ent = arg;
        if (ent->id == bridge_id) {
            ent->type = MEDIA_ENT_T_V4L2_SUBDEV_SENSOR;
            ent->dev.major = major(sensor_dev);
            ent->dev.minor = minor(sensor_dev);
            snprintf(ent->name, sizeof(ent->name), "m00_b_%.25s", sensor_entity.name);
        }
    }
    if (kind == 2 && ret < 0 && saved == ENOTTY &&
        req == RKMODULE_GET_MODULE_INFO) {
        /* Match the installed library's module-info ABI, including size. */
        if (_IOC_SIZE(req) < sizeof(struct rkmodule_base_inf)) {
            errno = EINVAL; return -1;
        }
        memset(arg, 0, _IOC_SIZE(req));
        struct rkmodule_base_inf *base = arg;
        snprintf(base->sensor, sizeof(base->sensor), "ov13850");
        /* Select the existing IQ preset; no factory/OTP data is invented. */
        snprintf(base->module, sizeof(base->module), "CMK-CT0116");
        snprintf(base->lens, sizeof(base->lens), "default");
        return 0;
    }
    if (kind == 2 && ret < 0 && req == VIDIOC_SUBDEV_G_FRAME_INTERVAL) {
        struct v4l2_subdev_frame_interval *fi = arg;
        if (fi->pad == 0 && !frame_interval(fd, &fi->interval)) return 0;
    }
    if (kind == 2 && ret < 0 &&
        !atomic_exchange(&reported[_IOC_NR(req)], 1))
        fprintf(stderr, "aiq-mainline: sensor ioctl 0x%lx failed: %s\n", req, strerror(saved));
    errno = saved;
    return ret;
}

#ifdef AIQ_TOPOLOGY_PROBE
int main(void)
{
    if (!ready) return 1;
    printf("%s %s\n", cif_media_path, isp_media_path);
    return 0;
}
#endif
