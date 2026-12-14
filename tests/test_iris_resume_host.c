/* Exercise the same post-D0 invalidation and ArmSmmu4K barriers as the KMD. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include "QcomIrisMmu.h"

enum { CB_OFFSET = 0x15000, BUDGET = 4 };

struct device {
    unsigned barriers, writes, reads, busy, fail_read, fail_barrier;
};

static int barrier(void *cookie)
{
    struct device *d = cookie;
    ++d->barriers;
    if (d->barriers == 1) assert(!d->writes && !d->reads);
    if (d->barriers == 2) assert(d->writes == 2 && !d->reads);
    if (d->barriers == 3) assert(d->reads > d->busy);
    return d->barriers == d->fail_barrier;
}

static int write_reg(void *cookie, size_t offset, uint32_t value)
{
    struct device *d = cookie;
    assert(d->barriers == 1 && d->writes < 2);
    if (d->writes == 0) assert(offset == CB_OFFSET + 0x618 && value == 0);
    else assert(offset == CB_OFFSET + 0x7f0 && value == UINT32_MAX);
    ++d->writes;
    return 0;
}

static int read_reg(void *cookie, size_t offset, uint32_t *value)
{
    struct device *d = cookie;
    assert(offset == CB_OFFSET + 0x7f4 && d->writes == 2 && d->barriers == 2);
    *value = ++d->reads <= d->busy;
    return d->fail_read;
}

int main(void)
{
    struct device d = {.busy = BUDGET};
    struct qcom_iris_mmu m = {
        .io = {.cookie = &d, .register_bytes = CB_OFFSET + 4096,
               .read32 = read_reg, .write32 = write_reg, .barrier = barrier},
        .poll_budget = BUDGET,
    };
    assert(qcom_iris_mmu_sync_restored(&m, CB_OFFSET) == -EINVAL && d.writes == 0);
    m.programmed = true;
    assert(qcom_iris_mmu_sync_restored(&m, CB_OFFSET) == -ETIMEDOUT);
    assert(m.last_status == ArmSmmu4KTimeout && m.poisoned && m.programmed);
    assert(d.reads == BUDGET && d.barriers == 2);
    d = (struct device){.busy = BUDGET - 1};
    assert(qcom_iris_mmu_sync_restored(&m, CB_OFFSET) == -EINVAL && d.writes == 0);
    qcom_iris_mmu_reset_poison(&m);
    assert(qcom_iris_mmu_sync_restored(&m, CB_OFFSET) == 0);
    assert(m.last_status == ArmSmmu4KSuccess && !m.poisoned);
    assert(d.reads == BUDGET && d.barriers == 3);
    d = (struct device){.fail_read = 1};
    assert(qcom_iris_mmu_sync_restored(&m, CB_OFFSET) == -EIO);
    assert(m.poisoned && d.reads == 1 && d.barriers == 2);
    qcom_iris_mmu_reset_poison(&m);
    d = (struct device){.fail_barrier = 3};
    assert(qcom_iris_mmu_sync_restored(&m, CB_OFFSET) == -EIO);
    assert(m.poisoned && d.reads == 1 && d.barriers == 3);
    puts("IRIS_SMMU_RESUME_TEST=PASS");
    return 0;
}
