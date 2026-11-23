// SPDX-License-Identifier: GPL-2.0-only
/* Opt-in recovery for temporary Hotdog kernel bring-up. */
#include <linux/init.h>
#include <linux/jiffies.h>
#include <linux/kmsg_dump.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/reboot.h>
#include <linux/sched/debug.h>
#include <linux/syscalls.h>
#include <linux/timer.h>
#include <linux/workqueue.h>

static unsigned int rescue_timeout;
static bool rescue_disarm;
module_param_named(timeout, rescue_timeout, uint, 0400);
MODULE_PARM_DESC(timeout, "Early boot rescue deadline in seconds; zero disables");
module_param_named(disarm, rescue_disarm, bool, 0600);
MODULE_PARM_DESC(disarm, "Set to Y after verifying SSH and the intended root");

static struct timer_list emergency_timer;

static void hotdog_force_restart(struct timer_list *timer)
{
	pr_emerg("hotdog rescue: shutdown stalled, forcing reset\n");
	kmsg_dump_desc(KMSG_DUMP_EMERG, "Hotdog rescue shutdown stalled");
	emergency_restart();
}

static void hotdog_rescue_work(struct work_struct *work)
{
	if (READ_ONCE(rescue_disarm)) {
		pr_info("hotdog rescue: disarmed\n");
		return;
	}

	pr_emerg("hotdog rescue: deadline reached, requesting fastboot\n");
	mod_timer(&emergency_timer, jiffies + 15 * HZ);
	show_state_filter(TASK_UNINTERRUPTIBLE);
	kmsg_dump_desc(KMSG_DUMP_SHUTDOWN, "Hotdog rescue deadline");
	ksys_sync();
	kernel_restart("bootloader");
}

static DECLARE_DELAYED_WORK(rescue_work, hotdog_rescue_work);

static int __init hotdog_boot_rescue_init(void)
{
	u32 project_id;
	bool hotdog = of_machine_is_compatible("oneplus,hotdog") ||
		(of_machine_is_compatible("qcom,sm8150") &&
		 !of_property_read_u32(of_root, "oplus,dtsi_no", &project_id) &&
		 project_id == 19801);

	if (!rescue_timeout || !hotdog)
		return 0;
	if (rescue_timeout < 60 || rescue_timeout > 3600)
		return -EINVAL;

	timer_setup(&emergency_timer, hotdog_force_restart, 0);
	schedule_delayed_work(&rescue_work, rescue_timeout * HZ);
	pr_notice("hotdog rescue: armed for %u seconds before driver probing\n",
		  rescue_timeout);
	return 0;
}
core_initcall(hotdog_boot_rescue_init);

MODULE_DESCRIPTION("Opt-in early Hotdog boot rescue timer");
MODULE_LICENSE("GPL");
