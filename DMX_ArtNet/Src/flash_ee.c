#include "flash_ee.h"

/* The final two 4 KiB regions are reserved for configuration and failover. */
#define PAGE_SIZE 4096
#define PAGE_NUM 126
#define FLASH_OFFSET 0x08000000
#define CONFIG_HEADER 0xA0A0A0A0
#define CONFIG_VERSION_LEGACY 0x0123ABCD
#define CONFIG_VERSION_SNAPSHOT 0x0123ABCE
#define FLASH_ERRORS (FLASH_SR_OPERR | FLASH_SR_PROGERR | FLASH_SR_WRPERR | FLASH_SR_PGAERR | \
                      FLASH_SR_SIZERR | FLASH_SR_PGSERR | FLASH_SR_MISERR | FLASH_SR_FASTERR | FLASH_SR_RDERR)

_Static_assert(sizeof(CONFIG) % sizeof(unsigned int) == 0, "CONFIG must contain whole flash words");
_Static_assert(2 + 2 * (sizeof(CONFIG) / sizeof(unsigned int)) <= PAGE_SIZE / sizeof(unsigned int),
               "CONFIG snapshot must fit in the reserved flash region");

static volatile unsigned int *FlashConfigPage = (volatile unsigned int *)(FLASH_OFFSET + (PAGE_NUM * PAGE_SIZE));
static volatile unsigned int *FlashFailoverPage = (volatile unsigned int *)(FLASH_OFFSET + ((PAGE_NUM + 1) * PAGE_SIZE));
static unsigned int currentOffset = -1;
static unsigned int dataCacheEnabled;
volatile unsigned int EE_LastError;

static int EE_EraseRegion(unsigned int region);
static int EE_WritePair(volatile unsigned int *page, unsigned int offset, unsigned int first, unsigned int second);
static int EE_WriteSnapshot(const CONFIG *config);
static void EE_UnlockFlash();
static void EE_LockFlash();

static void EE_UnlockFlash() {
    while (FLASH->SR & FLASH_SR_BSY) {
    }

    dataCacheEnabled = FLASH->ACR & FLASH_ACR_DCEN;
    FLASH->ACR &= ~FLASH_ACR_DCEN;
    FLASH->ACR |= FLASH_ACR_DCRST;
    FLASH->ACR &= ~FLASH_ACR_DCRST;
    FLASH->KEYR = 0x45670123;
    FLASH->KEYR = 0xCDEF89AB;
}

static void EE_LockFlash() {
    while (FLASH->SR & FLASH_SR_BSY) {
    }

    FLASH->CR |= FLASH_CR_LOCK;
    FLASH->ACR |= FLASH_ACR_DCRST;
    FLASH->ACR &= ~FLASH_ACR_DCRST;
    FLASH->ACR |= dataCacheEnabled;
}

static int EE_EraseRegion(unsigned int region) {
    unsigned int dualBank = (FLASH->OPTR & FLASH_OPTR_DBANK) != 0;
    unsigned int page = dualBank ? (region - 64) * 2 : region;
    unsigned int bank = dualBank && !(SYSCFG->MEMRMP & SYSCFG_MEMRMP_FB_MODE) ? FLASH_CR_BKER : 0;

    for (unsigned int i = 0; i < (dualBank ? 2u : 1u); i++) {
        while (FLASH->SR & FLASH_SR_BSY) {
        }
        FLASH->SR = FLASH_ERRORS | FLASH_SR_EOP;
        FLASH->CR = (FLASH->CR & ~(FLASH_CR_PNB_Msk | FLASH_CR_BKER)) |
                    FLASH_CR_PER | bank | ((page + i) << FLASH_CR_PNB_Pos);
        FLASH->CR |= FLASH_CR_STRT;
        while (FLASH->SR & FLASH_SR_BSY) {
        }
        FLASH->CR &= ~FLASH_CR_PER;
        if (FLASH->SR & FLASH_ERRORS) {
            EE_LastError |= FLASH->SR & FLASH_ERRORS;
            return 0;
        }
    }
    return 1;
}

static int EE_WritePair(volatile unsigned int *page, unsigned int offset, unsigned int first, unsigned int second) {
    FLASH->SR = FLASH_ERRORS | FLASH_SR_EOP;
    FLASH->CR |= FLASH_CR_PG;
    page[offset] = first;
    __ISB();
    page[offset + 1] = second;
    while (FLASH->SR & FLASH_SR_BSY) {
    }
    FLASH->CR &= ~FLASH_CR_PG;
    EE_LastError |= FLASH->SR & FLASH_ERRORS;
    return (FLASH->SR & FLASH_ERRORS) == 0;
}

static int EE_WriteSnapshot(const CONFIG *config) {
    const unsigned int *words = (const unsigned int *)config;
    currentOffset = (unsigned int)-1;
    if (!EE_EraseRegion(PAGE_NUM)) {
        return 0;
    }

    for (unsigned int i = 0; i < sizeof(CONFIG) / sizeof(unsigned int); i++) {
        if (!EE_WritePair(FlashConfigPage, 2 + i * 2, i, words[i])) {
            return 0;
        }
    }
    if (!EE_WritePair(FlashConfigPage, 0, CONFIG_HEADER, CONFIG_VERSION_SNAPSHOT)) {
        return 0;
    }
    currentOffset = 2 + 2 * (sizeof(CONFIG) / sizeof(unsigned int));
    return 1;
}

void EE_ReadConfig(CONFIG *ptr) {
    unsigned int header = FlashConfigPage[0];
    unsigned int version = FlashConfigPage[1];
    if (header != CONFIG_HEADER || (version != CONFIG_VERSION_LEGACY && version != CONFIG_VERSION_SNAPSHOT)) {
        EE_UnlockFlash();
        EE_WriteSnapshot(ptr);
        EE_LockFlash();
    } else {
        for (currentOffset = 2; currentOffset < PAGE_SIZE / sizeof(int); currentOffset += 2) {
            unsigned int addr = FlashConfigPage[currentOffset];
            unsigned int val = FlashConfigPage[currentOffset + 1];

            if (addr == 0xFFFFFFFF) {
                break;
            }
            if (addr >= sizeof(CONFIG) / sizeof(unsigned int)) {
                EE_LastError |= EE_ERROR_INVALID_RECORD;
                currentOffset = (unsigned int)-1;
                return;
            }
            *(((unsigned int *)ptr) + addr) = val;
        }
        if (version == CONFIG_VERSION_LEGACY) {
            EE_UnlockFlash();
            EE_WriteSnapshot(ptr);
            EE_LockFlash();
        }
    }
}

void EE_WriteConfig(CONFIG *config) {
    CONFIG active = Config_GetDefault();
    EE_ReadConfig(&active);

    unsigned int *srcPtr = (unsigned int *)config;
    unsigned int *origPtr = (unsigned int *)&active;

    unsigned int changes = 0;

    for (int i = 0; i < sizeof(CONFIG) / sizeof(int); i++) {
        if (srcPtr[i] != origPtr[i]) {
            changes++;
        }
    }

    if (currentOffset == (unsigned int)-1) {
        return;
    }
    unsigned int free = ((PAGE_SIZE / sizeof(int)) - currentOffset) / 2;

    if (changes > 0) {
        EE_UnlockFlash();
        if (free < changes) {
            EE_WriteSnapshot(config);
        } else {
            for (int i = 0; i < sizeof(CONFIG) / sizeof(int); i++) {
                if (srcPtr[i] != origPtr[i]) {
                    if (!EE_WritePair(FlashConfigPage, currentOffset, i, srcPtr[i])) {
                        currentOffset = (unsigned int)-1;
                        break;
                    }
                    currentOffset += 2;
                }
            }
        }
        EE_LockFlash();
    }
}

void EE_ClearConfig(const CONFIG *config) {
    EE_UnlockFlash();
    if (EE_WriteSnapshot(config)) {
        EE_EraseRegion(PAGE_NUM + 1);
    }
    EE_LockFlash();
}

void EE_ReadFailover(unsigned char *buffer, int idx) {
    if (idx >= 0 && idx < 4) {
        memcpy(buffer, ((unsigned char *)FlashFailoverPage) + idx * 512, 512);
    }
}

void EE_WriteFailover(const unsigned char *buffer, unsigned char art_port) {
    char buffers[4][512];
    memcpy(buffers, (unsigned char *)FlashFailoverPage, 4 * 512);
    memcpy(buffers[art_port], buffer, 512);

    EE_UnlockFlash();
    if (!EE_EraseRegion(PAGE_NUM + 1)) {
        EE_LockFlash();
        return;
    }

    for (int i = 0; i < 4; i++) {
        // change to 4 byte width
        unsigned int *page = (unsigned int *)buffers[i];

        for (int x = 0; x < 128; x += 2) {
            if (!EE_WritePair(FlashFailoverPage, i * 128 + x, page[x], page[x + 1])) {
                EE_LockFlash();
                return;
            }
        }
    }

    EE_LockFlash();
}
