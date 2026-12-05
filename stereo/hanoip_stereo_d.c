#define LOG_TAG "hanoip_stereo_d"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sound/asound.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/system_properties.h>
#include <unistd.h>
#include <cutils/properties.h>
#include <log/log.h>

#define PROP_MUSIC_VOL "sys.audio.hanoip.music_vol"
#define AW882XX_REG_PATH "/sys/devices/platform/soc/888000.i2c/i2c-0/0-0034/reg"
#define RX0_UNITY_VOL 84
#define EAR_PA_STOCK_GAIN 0 /* G_6_DB */

/* v3.3 Sweet-Spot Dual-Speaker True Stereo Balance Curve (STREAM_MUSIC 0..15) */
static const int rx0_curve[16] = {
    84,  /* 0: mute */
    110, /* 1: +26 dB */
    108, /* 2: +24 dB */
    106, /* 3: +22 dB */
    104, /* 4: +20 dB */
    102, /* 5: +18 dB */
    100, /* 6: +16 dB */
    98,  /* 7: +14 dB */
    97,  /* 8: +13 dB */
    96,  /* 9: +12 dB */
    94,  /* 10: +10 dB */
    92,  /* 11:  +8 dB */
    90,  /* 12:  +6 dB */
    88,  /* 13:  +4 dB */
    86,  /* 14:  +2 dB */
    84   /* 15:   0 dB */
};

/* EAR PA GAIN enum: 0 = G_6_DB (+6 dB), 1 = G_4P5_DB (+4.5 dB) */
static const int ear_pa_curve[16] = {
    1,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    1, 1, 1, 1, 1
};

/* aw882xx HAGCCFG4 (0x0c) upper byte: 0.5 dB attenuation/step (12 = -6.0 dB, 0 = 0 dB) */
static const int aw_atten_curve[16] = {
    0, 16, 16, 16, 15, 14, 14, 13, 12, 10, 8, 5, 3, 2, 0, 0
};

static int alsa_fd = -1;
static unsigned int id_rx0 = 0;
static unsigned int id_ear_pa = 0;
static unsigned int id_ear_rdac = 0;
static unsigned int id_mi2s[24];
static int num_mi2s = 0;
static unsigned int id_voice[8];
static int num_voice = 0;
static int stereo_was_active = 0;
static int last_aw_atten = -1;
static pthread_mutex_t apply_lock = PTHREAD_MUTEX_INITIALIZER;

static long ctl_get(unsigned int numid) {
    struct snd_ctl_elem_value val;
    memset(&val, 0, sizeof(val));
    val.id.numid = numid;
    if (ioctl(alsa_fd, SNDRV_CTL_IOCTL_ELEM_READ, &val) < 0) return -1;
    return val.value.integer.value[0];
}

static int ctl_set(unsigned int numid, long v) {
    struct snd_ctl_elem_value val;
    memset(&val, 0, sizeof(val));
    val.id.numid = numid;
    val.value.integer.value[0] = v;
    return ioctl(alsa_fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val);
}

static int aw_write_reg(unsigned int reg, unsigned int val) {
    int rfd = open(AW882XX_REG_PATH, O_WRONLY);
    if (rfd < 0) return -1;
    char buf[32];
    int len = snprintf(buf, sizeof(buf), "0x%02x 0x%04x\n", reg, val);
    int ret = (write(rfd, buf, (size_t)len) == len) ? 0 : -1;
    close(rfd);
    return ret;
}

static int is_stereo_speaker_active(void) {
    if (ctl_get(id_ear_rdac) != 1) return 0;
    for (int i = 0; i < num_mi2s; i++) {
        if (ctl_get(id_mi2s[i]) == 1) return 1;
    }
    return 0;
}

static int read_music_vol(void) {
    int vol = property_get_int32(PROP_MUSIC_VOL, 7);
    if (vol < 0) return -1;
    if (vol > 15) vol = 15;
    return vol;
}

static int is_voice_call_active(int vol) {
    if (vol < 0) return 1;
    for (int i = 0; i < num_voice; i++) {
        if (ctl_get(id_voice[i]) == 1) return 1;
    }
    return 0;
}

static void apply_curve(int force_aw) {
    pthread_mutex_lock(&apply_lock);
    int vol = read_music_vol();
    if (is_voice_call_active(vol) || !is_stereo_speaker_active()) {
        /*
         * Always restore unity 0 dB gain (84) outside active non-call
         * dual-speaker media playback so handset calls never inherit
         * low-volume media boost (libaudioroute cache skips unchanged writes).
         */
        if (ctl_get(id_rx0) != RX0_UNITY_VOL) {
            ctl_set(id_rx0, RX0_UNITY_VOL);
        }
        if (stereo_was_active) {
            if (id_ear_pa && ctl_get(id_ear_pa) != EAR_PA_STOCK_GAIN) {
                ctl_set(id_ear_pa, EAR_PA_STOCK_GAIN);
            }
            aw_write_reg(0x0c, 0x0064);
            stereo_was_active = 0;
        }
        last_aw_atten = -1;
        pthread_mutex_unlock(&apply_lock);
        return;
    }

    int target_rx0 = rx0_curve[vol];
    int target_pa = ear_pa_curve[vol];
    int target_aw = aw_atten_curve[vol];

    if (ctl_get(id_rx0) != target_rx0) {
        ctl_set(id_rx0, target_rx0);
    }
    if (id_ear_pa && ctl_get(id_ear_pa) != target_pa) {
        ctl_set(id_ear_pa, target_pa);
    }
    if (force_aw || last_aw_atten != target_aw) {
        /* Right channel (CHSEL=2 -> 0x1808) + bottom speaker attenuation (0x0c) */
        aw_write_reg(0x06, 0x1808);
        if (aw_write_reg(0x0c, ((unsigned int)target_aw << 8) | 0x0064) == 0) {
            last_aw_atten = target_aw;
        }
    }
    stereo_was_active = 1;
    pthread_mutex_unlock(&apply_lock);
}

static void *prop_watcher_thread(void *arg) {
    (void)arg;
    uint32_t serial = 0;
    for (;;) {
        const prop_info *pi = __system_property_find(PROP_MUSIC_VOL);
        if (!pi) {
            __system_property_wait(NULL, serial, &serial, NULL);
            continue;
        }
        apply_curve(0);
        __system_property_wait(pi, serial, &serial, NULL);
    }
    return NULL;
}

int main(void) {
    for (int retry = 0; retry < 30; retry++) {
        alsa_fd = open("/dev/snd/controlC0", O_RDWR);
        if (alsa_fd >= 0) break;
        sleep(1);
    }
    if (alsa_fd < 0) {
        ALOGE("Failed to open /dev/snd/controlC0: %s", strerror(errno));
        return 1;
    }

    struct snd_ctl_elem_list list;
    memset(&list, 0, sizeof(list));
    if (ioctl(alsa_fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) < 0) return 1;
    struct snd_ctl_elem_id *pids = calloc(list.count, sizeof(*pids));
    if (!pids) return 1;
    list.space = list.count;
    list.pids = pids;
    if (ioctl(alsa_fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) < 0) {
        free(pids);
        return 1;
    }

    for (unsigned i = 0; i < list.used; i++) {
        const char *name = (const char *)pids[i].name;
        if (strcmp(name, "RX_RX0 Digital Volume") == 0) {
            id_rx0 = pids[i].numid;
        } else if (strcmp(name, "EAR PA GAIN") == 0) {
            id_ear_pa = pids[i].numid;
        } else if (strcmp(name, "EAR_RDAC Switch") == 0) {
            id_ear_rdac = pids[i].numid;
        } else if (strncmp(name, "SEC_MI2S_RX Audio Mixer MultiMedia", 34) == 0 && num_mi2s < 24) {
            id_mi2s[num_mi2s++] = pids[i].numid;
        } else if (strncmp(name, "RX_CDC_DMA_RX_0_Voice Mixer", 27) == 0 && num_voice < 8) {
            id_voice[num_voice++] = pids[i].numid;
        }
    }
    free(pids);

    if (!id_rx0 || !id_ear_rdac || num_mi2s == 0) {
        ALOGE("Missing ALSA controls (rx0=%u ear=%u mi2s=%d)", id_rx0, id_ear_rdac, num_mi2s);
        return 1;
    }

    int sub = 1;
    ioctl(alsa_fd, SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &sub);
    ALOGI("Started (rx0=%u, ear_pa=%u, ear=%u, mi2s=%d, voice=%d)",
          id_rx0, id_ear_pa, id_ear_rdac, num_mi2s, num_voice);

    pthread_t th;
    pthread_create(&th, NULL, prop_watcher_thread, NULL);

    apply_curve(1);

    struct pollfd pfd = { .fd = alsa_fd, .events = POLLIN };
    for (;;) {
        int ret = poll(&pfd, 1, -1);
        if (ret > 0 && (pfd.revents & POLLIN)) {
            struct snd_ctl_event ev;
            while (read(alsa_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                struct pollfd chk = { .fd = alsa_fd, .events = POLLIN };
                if (poll(&chk, 1, 0) <= 0) break;
            }
            apply_curve(1);
        }
    }
    return 0;
}
