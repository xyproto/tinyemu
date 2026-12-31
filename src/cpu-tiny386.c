#include <stdbool.h>
static bool single;
#include "dbg.h"
#include "dis.h"
#include "emu.h"
#include "env.h"
#include "i386.inc"
#include "os.h"
#include "utils.h"
#include <limits.h>

enum
{
    STUBS = 0xfd000,
    STUB_SEG = 0xf000,
    SLICE = 4096,
    MEMORY = 0x110000
};

static CPUI386 *cpu;
static uint16_t irqs;
static unsigned speed, executed;
static EMU_CLOCK_TYPE next_sleep;

static u8 in8(void *p, int port)
{
    return read_port(port);
}
static u16 in16(void *p, int port)
{
    u16 low = read_port(port);
    return low | read_port(port + 1) << 8;
}
static u32 in32(void *p, int port)
{
    u32 low = in16(p, port);
    return low | (u32)in16(p, port + 2) << 16;
}

static void out8(void *p, int port, u8 v)
{
    write_port(port, v);
}
static void out16(void *p, int port, u16 v)
{
    write_port(port, v);
    write_port(port + 1, v >> 8);
}
static void out32(void *p, int port, u32 v)
{
    out16(p, port, v);
    out16(p, port + 2, v >> 16);
}

static int next_irq(void *p)
{
    int irq = __builtin_ctz(irqs);
    debug(debug_int, "handle irq, mask=$%04x irq=%d\n", irqs, irq);
    irqs &= irqs - 1;
    cpu->intr = irqs;
    return irq < 8 ? 8 + irq : 0x68 + irq;
}

void init_cpu(void)
{
    CPU_CB *cb;
    cpu = cpui386_new(4, (char *)memory, MEMORY, &cb);
    cpui386_enable_fpu(cpu);
    cb->pic_read_irq = next_irq;
    cb->io_read8 = in8, cb->io_read16 = in16, cb->io_read32 = in32;
    cb->io_write8 = out8, cb->io_write16 = out16, cb->io_write32 = out32;
    for(int i = SEG_ES; i <= SEG_GS; i++)
        set_seg(cpu, i, 0x70);
    cpuSetIP(0x100);

    const char *s = getenv(ENV_CPUSPEED);
    int n = s ? atoi(s) : 0;
    speed = n > 0 && n <= INT_MAX / 2 ? n : 0;
    emu_get_time(&next_sleep);
    emu_advance_time(1000, &next_sleep);
}

static void place_stubs(void)
{
    for(int i = 0; i < 256; i++)
        if(get32(i * 4) == (unsigned)i)
        {
            put16(i * 4, STUBS - STUB_SEG * 16 + i);
            put16(i * 4 + 2, STUB_SEG);
            memory[STUBS + i] = 0xf4;
        }
}

static int stub_at(uint32_t addr)
{
    return addr >= STUBS && addr < STUBS + 256 && memory[addr] == 0xf4
               ? (int)(addr - STUBS)
               : -1;
}

static uint32_t code_address(void)
{
    return cpuGetAddress(cpuGetCS(), cpuGetIP());
}

static void trace(void)
{
    uword saved = cpu->flags;
    refresh_flags(cpu);
    unsigned f = cpu->flags, ip = cpuGetIP();
    cpu->flags = saved;
    int stub = stub_at(code_address());
    debug(debug_cpu, "AX=%04X BX=%04X CX=%04X DX=%04X SP=%04X BP=%04X SI=%04X DI=%04X ",
          cpuGetAX(), cpuGetBX(), cpuGetCX(), cpuGetDX(), cpuGetSP(), cpuGetBP(),
          cpuGetSI(), cpuGetDI());
    debug(debug_cpu, "DS=%04X ES=%04X SS=%04X CS=%04X IP=%04X %s %s %s %s %s %s %s %s ",
          cpuGetDS(), cpuGetES(), cpuGetSS(), cpuGetCS(), ip, f & OF ? "OV" : "NV",
          f & DF ? "DN" : "UP", f & IF ? "EI" : "DI", f & SF ? "NG" : "PL",
          f & ZF ? "ZR" : "NZ", f & AF ? "AC" : "NA", f & PF ? "PE" : "PO",
          f & CF ? "CY" : "NC");
    if(stub >= 0)
        debug(debug_cpu, "%04X:%04X IRET    (EMU %02X)\n", cpuGetCS(), ip, stub);
    else
        debug(debug_cpu, "%04X:%04X %s\n", cpuGetCS(), ip,
              disa(memory + code_address(), ip, 4));
}

static void halted(void)
{
    int stub = stub_at(code_address() - 1);
    if(stub < 0)
    {
        if(!(cpu->flags & IF))
        {
            printf("HALT instruction!\n");
            exit(0);
        }
        while(!exit_cpu)
            usleep(10000);
        return;
    }
    cpu->halt = false;
    bios_routine(stub);
    int ip = cpuPopWord(), cs = cpuPopWord();
    cpu->cc.mask = 0;
    cpu->flags = ((cpu->flags & 0xffff0000) | cpuPopWord() | 2) & EFLAGS_MASK;
    cpuSetCS(cs);
    cpuSetIP(ip);
}

static void exception(void)
{
    int n = cpu->excno;
    if(n != EX_UD && n != EX_BP && n != EX_OF &&
       stub_at(cpuGetAddress(get16(n * 4 + 2), get16(n * 4))) >= 0)
        print_error(n == EX_DE ? "divide error at cs:ip = %04X:%04X\n"
                               : "processor exception at cs:ip = %04X:%04X\n",
                    cpuGetCS(), cpuGetIP());
    call_isr(cpu, n, false, 1);
}

static void throttle(unsigned n)
{
    executed += n;
    while(speed && executed >= speed)
    {
        while(!emu_compare_time(&next_sleep))
            usleep(500);
        emu_advance_time(1000, &next_sleep);
        executed -= speed;
    }
}

void execute(void)
{
    static bool started;
    if(!started)
        place_stubs();
    started = true;
    while(!exit_cpu)
    {
        if(cpu->intr && (cpu->flags & IF))
        {
            cpu->halt = false;
            call_isr(cpu, next_irq(NULL), false, 1);
        }
        if(cpu->halt)
        {
            halted();
            continue;
        }
        bool tracing = debug_active(debug_cpu), step = cpu->flags & TF;
        single = tracing || step;
        int n = single ? 1 : speed && speed < SLICE ? speed : SLICE;
        if(tracing)
            trace();
        long before = cpu->cycle;
        if(!cpui386_exec(cpu, n))
            exception();
        else if(step && !cpu->halt)
            call_isr(cpu, EX_DB, false, 1);
        throttle(cpu->cycle - before);
    }
}

void cpu_usleep(int us)
{
    usleep(us);
    if(speed)
    {
        emu_get_time(&next_sleep);
        if(executed < speed)
            emu_advance_time(1000 - 1000ull * executed / speed, &next_sleep);
        executed = 0;
    }
}

void cpuTriggerIRQ(int num)
{
    irqs |= 1 << num;
    cpui386_raise_irq(cpu);
}

void cpuSetAL(unsigned v)
{
    sreg8(0, v);
}

#define GPR(NAME, N)                                                                     \
    void cpuSet##NAME(unsigned v)                                                        \
    {                                                                                    \
        sreg16(N, v);                                                                    \
    }                                                                                    \
    unsigned cpuGet##NAME(void)                                                          \
    {                                                                                    \
        return lreg16(N);                                                                \
    }
GPR(AX, 0)
GPR(CX, 1)
GPR(DX, 2)
GPR(BX, 3)
GPR(SP, 4)
GPR(BP, 5)
GPR(SI, 6)
GPR(DI, 7)

#define SEGMENT(NAME)                                                                    \
    void cpuSet##NAME(unsigned v)                                                        \
    {                                                                                    \
        set_seg(cpu, SEG_##NAME, v);                                                     \
    }                                                                                    \
    unsigned cpuGet##NAME(void)                                                          \
    {                                                                                    \
        return cpu->seg[SEG_##NAME].sel;                                                 \
    }
SEGMENT(ES)
SEGMENT(CS)
SEGMENT(SS)
SEGMENT(DS)

void cpuSetIP(unsigned v)
{
    cpu->ip = cpu->next_ip = v & 0xffff;
}
unsigned cpuGetIP(void)
{
    return cpu->ip & 0xffff;
}

static int stacked_flags(void)
{
    return cpuGetAddress(cpuGetSS(), cpuGetSP() + 4);
}
void cpuSetFlag(enum cpuFlags flag)
{
    put16(stacked_flags(), get16(stacked_flags()) | flag);
}
void cpuClrFlag(enum cpuFlags flag)
{
    put16(stacked_flags(), get16(stacked_flags()) & ~flag);
}
void cpuSetStartupFlag(enum cpuFlags flag)
{
    cpu_setflags(cpu, flag, 0);
}
void cpuClrStartupFlag(enum cpuFlags flag)
{
    cpu_setflags(cpu, 0, flag);
}

int cpuGetAddress(uint16_t segment, uint16_t offset)
{
    return 0xfffff & (segment * 16 + offset);
}
int cpuGetAddrDS(uint16_t offset)
{
    return cpuGetAddress(cpuGetDS(), offset);
}
int cpuGetAddrES(uint16_t offset)
{
    return cpuGetAddress(cpuGetES(), offset);
}
uint16_t cpuGetStack(uint16_t disp)
{
    return get16(cpuGetAddress(cpuGetSS(), cpuGetSP() + disp));
}
