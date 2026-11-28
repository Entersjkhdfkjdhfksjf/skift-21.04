#include <libsystem/Assert.h>
#include <libsystem/Logger.h>
#include <libsystem/io/Stream.h>

#include "kernel/interrupts/Dispatcher.h"
#include "kernel/interrupts/Interupts.h"
#include "kernel/memory/Memory.h"
#include "kernel/scheduling/Scheduler.h"
#include "kernel/system/System.h"
#include "kernel/tasking/Syscalls.h"

#include "archs/VirtualMemory.h"
#include "archs/x86/kernel/PIC.h"
#include "archs/x86_64/kernel/Interrupts.h"
#include "archs/x86_64/kernel/x86_64.h"

static const char *_exception_messages[32] = {
    "Division by zero",
    "Debug",
    "Non-maskable interrupt",
    "Breakpoint",
    "Detected overflow",
    "Out-of-bounds",
    "Invalid opcode",
    "No coprocessor",
    "Double fault",
    "Coprocessor segment overrun",
    "Bad TSS",
    "Segment not present",
    "Stack fault",
    "General protection fault",
    "Page fault",
    "Unknown interrupt",
    "Coprocessor fault",
    "Alignment check",
    "Machine check",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
    "Reserved",
};

// x86 page fault error code bits (Intel SDM Vol 3A, 4.7): bit 0 set means
// the faulting page WAS present (a protection violation, not a missing
// mapping); bit 1 set means the access was a write.
#define PAGE_FAULT_ERR_PRESENT (1 << 0)
#define PAGE_FAULT_ERR_WRITE (1 << 1)

extern "C" uint32_t interrupts_handler(uintptr_t esp, InterruptStackFrame stackframe)
{
    if (stackframe.intno < 32)
    {
        if (stackframe.intno == 14 &&
            (stackframe.err & (PAGE_FAULT_ERR_PRESENT | PAGE_FAULT_ERR_WRITE)) == (PAGE_FAULT_ERR_PRESENT | PAGE_FAULT_ERR_WRITE))
        {
            // A write to a page that IS mapped but isn't writable -- may be
            // a COW page (from userspace OR from a kernel syscall writing into
            // a user buffer). memory_handle_cow_fault() checks the PTE's
            // MEMORY_COW bit, so genuinely read-only pages fall through to
            // normal exception/panic handling.
            bool was_holding = interrupts_is_holding();
            if (was_holding)
            {
                interrupts_disable_holding();
            }

            void *address_space = scheduler_running()
                                      ? scheduler_running()->address_space
                                      : arch_kernel_address_space();

            bool resolved = memory_handle_cow_fault(address_space, CR2());

            if (was_holding)
            {
                interrupts_enable_holding();
            }

            if (resolved)
            {
                return esp;
            }
        }

        if (stackframe.cs == 0x1B)
        {
            sti();

            logger_error("Task %s(%d) triggered an exception: '%s' %x.%x (IP=%08x CR2=%08x)",
                         scheduler_running()->name,
                         scheduler_running_id(),
                         _exception_messages[stackframe.intno],
                         stackframe.intno,
                         stackframe.err,
                         stackframe.eip,
                         CR2());

            task_dump(scheduler_running());
            arch_dump_stack_frame(reinterpret_cast<void *>(&stackframe));

            scheduler_running()->cancel(-1);
        }
        else
        {
            system_panic_with_context(
                &stackframe,
                "CPU EXCEPTION: '%s' (INT:%d ERR:%x) !",
                _exception_messages[stackframe.intno],
                stackframe.intno,
                stackframe.err);
        }
    }
    else if (stackframe.intno < 48)
    {
        interrupts_disable_holding();

        int irq = stackframe.intno - 32;

        if (irq == 0)
        {
            system_tick();
            esp = schedule(esp);
        }
        else
        {
            dispatcher_dispatch(irq);
        }

        interrupts_enable_holding();
    }
    else if (stackframe.intno == 127)
    {
        interrupts_disable_holding();

        esp = schedule(esp);

        interrupts_enable_holding();
    }
    else if (stackframe.intno == 128)
    {
        sti();

        if (stackframe.eax == HJ_PROCESS_CLONE)
        {
            InterruptsRetainer retainer;

            auto usf = ((UserInterruptStackFrame *)&stackframe);

            *((int *)stackframe.ebx) = 0;

            auto child = task_clone(scheduler_running(), usf->user_esp, usf->eip);

            *((int *)stackframe.ebx) = child->id;

            cli();
            stackframe.eax = SUCCESS;
        }
        else
        {
            uint32_t result = task_do_syscall((Syscall)stackframe.eax, stackframe.ebx, stackframe.ecx, stackframe.edx, stackframe.esi, stackframe.edi);
            cli();
            stackframe.eax = result;
        }

        if (scheduler_running()->has_pending_user_restore)
        {
            task_apply_pending_user_restore(scheduler_running());
        }
    }

    pic_ack(stackframe.intno);

    return esp;
}
