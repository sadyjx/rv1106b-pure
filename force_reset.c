#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

#define TOPCRU_BASE 0x20060000
#define CRU_GLB_SRST_FST_VALUE 0x0C08
#define RESET_MAGIC_KEY 0xFDB9

int main(void)
{
    int                    fd;
    volatile unsigned int* cru_reg;

    printf("=== 强制复位测试 ===\n");
    printf("Target: TOPCRU @ 0x%08X\n", TOPCRU_BASE);
    printf("Register: CRU_GLB_SRST_FST_VALUE @ offset 0x%04X\n", CRU_GLB_SRST_FST_VALUE);
    printf("Phys Addr: 0x%08X\n", TOPCRU_BASE + CRU_GLB_SRST_FST_VALUE);
    printf("Write value: 0x%04X\n", RESET_MAGIC_KEY);
    printf("\n");

    fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd == -1) {
        perror("ERROR: open /dev/mem failed");
        return 1;
    }

    cru_reg = (volatile unsigned int*)mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, TOPCRU_BASE);
    if (cru_reg == MAP_FAILED) {
        perror("ERROR: mmap failed");
        close(fd);
        return 1;
    }

    printf("MMAP OK. About to write 0x%04X to trigger reset...\n", RESET_MAGIC_KEY);
    fflush(stdout);
    usleep(100000);  // 100ms 确保输出刷完

    *(cru_reg + (CRU_GLB_SRST_FST_VALUE / 4)) = RESET_MAGIC_KEY;

    // 如果能执行到这里说明复位失败
    printf("RESET FAILED! System did NOT reset.\n");

    munmap((void*)cru_reg, 4096);
    close(fd);
    return 1;
}
