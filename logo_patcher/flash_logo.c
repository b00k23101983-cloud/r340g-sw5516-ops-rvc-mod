#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/*
 * Безопасный прошивальщик загрузочной заставки R340G (6RF035187E, SW 5516)
 * в раздел /dev/mtd5 ("logo").
 *
 * Повторяет штатный протокол /opt/hmi (0x001fb1e0..0x001fbf64):
 *   - Формат .vcg: 800*480*4 (BGRA8888 сверху вниз) + 4 байта XOR (LE uint32_t) = 1536004 байт
 *   - Слот image2 (резервный для u-boot): offset 0x00300000
 *   - Слот image1 (основной для u-boot):  offset 0x00000000
 *   - Сначала прошивается и побайтово проверяется image2; только при 100% успехе — image1.
 */

#define LOGO_WIDTH        800U
#define LOGO_HEIGHT       480U
#define LOGO_PIX_BYTES    (LOGO_WIDTH * LOGO_HEIGHT * 4U)
#define LOGO_VCG_SIZE     (LOGO_PIX_BYTES + 4U)

#define MTD_BLOCK_SIZE    0x20000U
#define MTD_PAGE_SIZE     0x800U
#define SLOT_SIZE         0x300000U
#define SLOT_BLOCKS       (SLOT_SIZE / MTD_BLOCK_SIZE) /* 24 блока = 0x18 */
#define MAX_BAD_BLOCKS    12U
#define SLOT_IMAGE1_OFF   0x00000000ULL
#define SLOT_IMAGE2_OFF   0x00300000ULL

#define MEMGETINFO_IOCTL      0x80204d01UL
#define MEMERASE_IOCTL        0x40084d02UL
#define MEMGETBADBLOCK_IOCTL  0x40084d0bUL

struct mtd_info_user {
    uint8_t  type;
    uint32_t flags;
    uint32_t size;
    uint32_t erasesize;
    uint32_t writesize;
    uint32_t oobsize;
    uint64_t padding;
};

struct erase_info_user {
    uint32_t start;
    uint32_t length;
};

static int read_exact(int fd, uint8_t *dst, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t r = read(fd, dst + done, len - done);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        done += (size_t)r;
    }
    return 0;
}

static int write_exact(int fd, const uint8_t *src, size_t len) {
    size_t done = 0;
    while (done < len) {
        ssize_t w = write(fd, src + done, len - done);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        done += (size_t)w;
    }
    return 0;
}

static uint32_t calc_vcg_xor(const uint8_t *buf) {
    uint32_t x = 0;
    for (size_t i = 0; i < LOGO_PIX_BYTES; i += 4U) {
        uint32_t w = (uint32_t)buf[i] |
                     ((uint32_t)buf[i + 1U] << 8) |
                     ((uint32_t)buf[i + 2U] << 16) |
                     ((uint32_t)buf[i + 3U] << 24);
        x ^= w;
    }
    return x;
}

static int load_and_verify_vcg(const char *path, uint8_t **out_buf) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        printf("ERROR: cannot open input %s: %s\n", path, strerror(errno));
        return -1;
    }
    off_t sz = lseek(fd, 0, SEEK_END);
    if (sz != (off_t)LOGO_VCG_SIZE) {
        printf("ERROR: invalid .vcg size %ld (expected %u)\n", (long)sz, LOGO_VCG_SIZE);
        close(fd);
        return -1;
    }
    if (lseek(fd, 0, SEEK_SET) != 0) {
        printf("ERROR: lseek failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }
    uint8_t *buf = (uint8_t *)malloc(LOGO_VCG_SIZE);
    if (!buf) {
        printf("ERROR: out of memory (%u bytes)\n", LOGO_VCG_SIZE);
        close(fd);
        return -1;
    }
    if (read_exact(fd, buf, LOGO_VCG_SIZE) != 0) {
        printf("ERROR: failed to read %s: %s\n", path, strerror(errno));
        free(buf);
        close(fd);
        return -1;
    }
    close(fd);

    uint32_t got_xor = (uint32_t)buf[LOGO_PIX_BYTES] |
                       ((uint32_t)buf[LOGO_PIX_BYTES + 1U] << 8) |
                       ((uint32_t)buf[LOGO_PIX_BYTES + 2U] << 16) |
                       ((uint32_t)buf[LOGO_PIX_BYTES + 3U] << 24);
    uint32_t exp_xor = calc_vcg_xor(buf);
    if (got_xor != exp_xor) {
        printf("ERROR: .vcg checksum mismatch (got=0x%08x exp=0x%08x)\n", got_xor, exp_xor);
        free(buf);
        return -1;
    }
    *out_buf = buf;
    return 0;
}

static int is_bad_block(int fd, uint64_t off) {
    int64_t pos = (int64_t)off;
    int r = ioctl(fd, MEMGETBADBLOCK_IOCTL, &pos);
    if (r < 0) {
        printf("ERROR: MEMGETBADBLOCK at 0x%llx failed: %s\n", (unsigned long long)off, strerror(errno));
        return -1;
    }
    return r ? 1 : 0;
}

static int dump_mtd_image(int fd, uint64_t base_off, const char *backup_path) {
    if (!backup_path || !backup_path[0]) return 0;
    if (access(backup_path, F_OK) == 0) {
        printf("Original logo backup already exists: %s (keeping)\n", backup_path);
        return 0;
    }

    uint8_t *tmp = (uint8_t *)malloc(LOGO_VCG_SIZE);
    if (!tmp) {
        printf("ERROR: malloc failed for backup\n");
        return -1;
    }

    uint64_t off = base_off;
    uint64_t limit = base_off + SLOT_SIZE;
    size_t done = 0;
    uint8_t page[MTD_PAGE_SIZE];

    while (done < LOGO_VCG_SIZE) {
        if ((off & (MTD_BLOCK_SIZE - 1U)) == 0U) {
            int bad = 0;
            while (off < limit) {
                bad = is_bad_block(fd, off);
                if (bad < 0) {
                    free(tmp);
                    return -1;
                }
                if (!bad) break;
                printf("Backup: skipping bad block at 0x%llx\n", (unsigned long long)off);
                off += MTD_BLOCK_SIZE;
            }
            if (off >= limit) {
                printf("ERROR: backup exceeded slot bounds at 0x%llx\n", (unsigned long long)off);
                free(tmp);
                return -1;
            }
        }
        if (lseek(fd, (off_t)off, SEEK_SET) == (off_t)-1) {
            printf("ERROR: lseek backup at 0x%llx failed: %s\n", (unsigned long long)off, strerror(errno));
            free(tmp);
            return -1;
        }
        if (read_exact(fd, page, MTD_PAGE_SIZE) != 0) {
            printf("ERROR: read backup page at 0x%llx failed: %s\n", (unsigned long long)off, strerror(errno));
            free(tmp);
            return -1;
        }
        size_t chunk = LOGO_VCG_SIZE - done;
        if (chunk > MTD_PAGE_SIZE) chunk = MTD_PAGE_SIZE;
        memcpy(tmp + done, page, chunk);
        done += chunk;
        off += MTD_PAGE_SIZE;
    }

    int out_fd = open(backup_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) {
        printf("ERROR: cannot create backup %s: %s\n", backup_path, strerror(errno));
        free(tmp);
        return -1;
    }
    if (write_exact(out_fd, tmp, LOGO_VCG_SIZE) != 0) {
        printf("ERROR: write backup %s failed: %s\n", backup_path, strerror(errno));
        close(out_fd);
        free(tmp);
        return -1;
    }
    fsync(out_fd);
    close(out_fd);

    uint32_t got_xor = (uint32_t)tmp[LOGO_PIX_BYTES] |
                       ((uint32_t)tmp[LOGO_PIX_BYTES + 1U] << 8) |
                       ((uint32_t)tmp[LOGO_PIX_BYTES + 2U] << 16) |
                       ((uint32_t)tmp[LOGO_PIX_BYTES + 3U] << 24);
    uint32_t exp_xor = calc_vcg_xor(tmp);
    printf("Saved original logo backup: %s (%u bytes, xor=%s)\n",
           backup_path, LOGO_VCG_SIZE, (got_xor == exp_xor) ? "OK" : "DIFF");
    free(tmp);
    return 0;
}

static int erase_slot(int fd, uint64_t base_off) {
    uint32_t bad_cnt = 0;
    uint32_t erased = 0;
    uint64_t off = base_off;

    while (erased < SLOT_BLOCKS) {
        int bad = is_bad_block(fd, off);
        if (bad < 0) return -1;
        if (bad) {
            bad_cnt++;
            printf("Erase(0x%llx): bad block #%u at 0x%llx\n",
                   (unsigned long long)base_off, bad_cnt, (unsigned long long)off);
            if (bad_cnt > MAX_BAD_BLOCKS) {
                printf("ERROR: too many bad blocks (> %u) in slot 0x%llx\n",
                       MAX_BAD_BLOCKS, (unsigned long long)base_off);
                return -1;
            }
        } else {
            struct erase_info_user ei;
            ei.start = (uint32_t)off;
            ei.length = MTD_BLOCK_SIZE;
            if (ioctl(fd, MEMERASE_IOCTL, &ei) != 0) {
                printf("ERROR: MEMERASE at 0x%llx failed: %s\n",
                       (unsigned long long)off, strerror(errno));
                return -1;
            }
        }
        erased++;
        off += MTD_BLOCK_SIZE;
    }
    printf("Erase(0x%llx): %u blocks done (bad=%u)\n",
           (unsigned long long)base_off, erased, bad_cnt);
    return 0;
}

static int write_slot(int fd, uint64_t base_off, const uint8_t *buf, size_t len) {
    uint64_t off = base_off;
    uint64_t limit = base_off + SLOT_SIZE;
    size_t done = 0;
    uint32_t bad_cnt = 0;
    uint8_t page[MTD_PAGE_SIZE];

    while (done < len) {
        if ((off & (MTD_BLOCK_SIZE - 1U)) == 0U) {
            while (1) {
                if (off + MTD_BLOCK_SIZE > limit) {
                    printf("ERROR: write exceeded slot 0x%llx limit\n", (unsigned long long)base_off);
                    return -1;
                }
                int bad = is_bad_block(fd, off);
                if (bad < 0) return -1;
                if (!bad) break;
                bad_cnt++;
                if (bad_cnt > MAX_BAD_BLOCKS) {
                    printf("ERROR: write hit > %u bad blocks\n", MAX_BAD_BLOCKS);
                    return -1;
                }
                off += MTD_BLOCK_SIZE;
            }
        }
        if (lseek(fd, (off_t)off, SEEK_SET) == (off_t)-1) {
            printf("ERROR: lseek write at 0x%llx failed: %s\n", (unsigned long long)off, strerror(errno));
            return -1;
        }
        memset(page, 0xff, sizeof(page));
        size_t chunk = len - done;
        if (chunk > MTD_PAGE_SIZE) chunk = MTD_PAGE_SIZE;
        memcpy(page, buf + done, chunk);

        if (write_exact(fd, page, MTD_PAGE_SIZE) != 0) {
            printf("ERROR: write page at 0x%llx failed: %s\n", (unsigned long long)off, strerror(errno));
            return -1;
        }
        done += chunk;
        off += MTD_PAGE_SIZE;
    }
    fsync(fd);
    sync();
    printf("Write(0x%llx): %zu bytes OK\n", (unsigned long long)base_off, done);
    return 0;
}

static int verify_slot(int fd, uint64_t base_off, const uint8_t *buf, size_t len) {
    uint64_t off = base_off;
    uint64_t limit = base_off + SLOT_SIZE;
    size_t done = 0;
    uint32_t bad_cnt = 0;
    uint8_t page[MTD_PAGE_SIZE];

    while (done < len) {
        if ((off & (MTD_BLOCK_SIZE - 1U)) == 0U) {
            while (1) {
                if (off + MTD_BLOCK_SIZE > limit) {
                    printf("ERROR: verify exceeded slot 0x%llx limit\n", (unsigned long long)base_off);
                    return -1;
                }
                int bad = is_bad_block(fd, off);
                if (bad < 0) return -1;
                if (!bad) break;
                bad_cnt++;
                if (bad_cnt > MAX_BAD_BLOCKS) {
                    printf("ERROR: verify hit > %u bad blocks\n", MAX_BAD_BLOCKS);
                    return -1;
                }
                off += MTD_BLOCK_SIZE;
            }
        }
        if (lseek(fd, (off_t)off, SEEK_SET) == (off_t)-1) {
            printf("ERROR: lseek verify at 0x%llx failed: %s\n", (unsigned long long)off, strerror(errno));
            return -1;
        }
        if (read_exact(fd, page, MTD_PAGE_SIZE) != 0) {
            printf("ERROR: read verify page at 0x%llx failed: %s\n", (unsigned long long)off, strerror(errno));
            return -1;
        }
        size_t chunk = len - done;
        if (chunk > MTD_PAGE_SIZE) chunk = MTD_PAGE_SIZE;
        if (memcmp(page, buf + done, chunk) != 0) {
            printf("ERROR: verify mismatch at offset %zu (mtd 0x%llx)\n", done, (unsigned long long)off);
            return -1;
        }
        done += chunk;
        off += MTD_PAGE_SIZE;
    }
    printf("Verify(0x%llx): %zu bytes 100%% MATCH\n", (unsigned long long)base_off, done);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2) {
        printf("Usage: %s <input.vcg> [backup_out.vcg]\n", argv[0]);
        return 1;
    }
    const char *vcg_path = argv[1];
    const char *backup_path = (argc >= 3) ? argv[2] : NULL;

    uint8_t *buf = NULL;
    if (load_and_verify_vcg(vcg_path, &buf) != 0) {
        return 1;
    }
    printf("Loaded & verified %s (%u bytes)\n", vcg_path, LOGO_VCG_SIZE);

    int mtd = open("/dev/mtd5", O_RDWR);
    if (mtd < 0) {
        printf("ERROR: cannot open /dev/mtd5: %s\n", strerror(errno));
        free(buf);
        return 1;
    }

    struct mtd_info_user mi;
    memset(&mi, 0, sizeof(mi));
    if (ioctl(mtd, MEMGETINFO_IOCTL, &mi) != 0) {
        printf("ERROR: MEMGETINFO on /dev/mtd5 failed: %s\n", strerror(errno));
        close(mtd);
        free(buf);
        return 1;
    }
    printf("MTD5 info: type=%u size=0x%x erasesize=0x%x writesize=0x%x\n",
           mi.type, mi.size, mi.erasesize, mi.writesize);
    if (mi.size < (SLOT_IMAGE2_OFF + SLOT_SIZE) ||
        mi.erasesize != MTD_BLOCK_SIZE ||
        mi.writesize != MTD_PAGE_SIZE) {
        printf("ERROR: unexpected MTD5 geometry, aborting without modifying flash!\n");
        close(mtd);
        free(buf);
        return 1;
    }

    if (backup_path && dump_mtd_image(mtd, SLOT_IMAGE1_OFF, backup_path) != 0) {
        printf("WARNING: failed to save original logo backup (continuing safely)\n");
    }

    /* 1. Сначала пишем и проверяем резервный слот image2 (0x300000) */
    if (erase_slot(mtd, SLOT_IMAGE2_OFF) != 0 ||
        write_slot(mtd, SLOT_IMAGE2_OFF, buf, LOGO_VCG_SIZE) != 0 ||
        verify_slot(mtd, SLOT_IMAGE2_OFF, buf, LOGO_VCG_SIZE) != 0) {
        printf("ERROR: image2 (0x300000) failed, leaving image1 (0x0) untouched!\n");
        close(mtd);
        free(buf);
        return 1;
    }

    /* 2. Только после 100% успеха image2 пишем и проверяем основной слот image1 (0x0) */
    if (erase_slot(mtd, SLOT_IMAGE1_OFF) != 0 ||
        write_slot(mtd, SLOT_IMAGE1_OFF, buf, LOGO_VCG_SIZE) != 0 ||
        verify_slot(mtd, SLOT_IMAGE1_OFF, buf, LOGO_VCG_SIZE) != 0) {
        printf("ERROR: image1 (0x0) failed (image2 backup at 0x300000 is valid)\n");
        close(mtd);
        free(buf);
        return 1;
    }

    close(mtd);
    free(buf);
    sync();
    printf("FLASH LOGO SUCCESS (image1 + image2 verified)\n");
    return 0;
}
