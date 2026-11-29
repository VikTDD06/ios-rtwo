#pragma once

/* Report whether the virtual timer and SGIs reach EL1 (screen output). */
void gic_test(void);
/* IRQ exception entry while gic_test() runs. */
void gic_irq(void);
