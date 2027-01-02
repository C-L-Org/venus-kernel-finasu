// SPDX-License-Identifier: GPL-2.0
/*
 * nekocl_selftest.c - Neko-CL (venus 5.4.302) kernel module capability self-test
 *
 * Deliberately exercises the "kernel module features" a user-space loader relies on:
 *   load (init), unload (exit), module params, printk, kmalloc/vmalloc,
 *   ktime/jiffies, current task, kallsyms lookup via kprobe, kprobe
 *   register/unregister, procfs, sysfs, misc device, workqueue, timer.
 *
 * Every check records PASS/FAIL into a report readable from
 * /proc/nekocl_selftest (and /dev/nekocl_selftest, /sys/kernel/nekocl_selftest/summary)
 * so it can be verified from user space after insmod.
 *
 * insmod nekocl_selftest.ko param_int=42 param_str=hello param_bool=1
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/moduleparam.h>
#include <linux/version.h>
#include <generated/utsrelease.h>
#include <linux/fs.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/miscdevice.h>
#include <linux/slab.h>
#include <linux/vmalloc.h>
#include <linux/ktime.h>
#include <linux/jiffies.h>
#include <linux/delay.h>
#include <linux/kprobes.h>
#include <linux/kallsyms.h>
#include <linux/workqueue.h>
#include <linux/timer.h>
#include <linux/completion.h>
#include <linux/kobject.h>
#include <linux/sysfs.h>
#include <linux/sched.h>
#include <linux/string.h>

#define NS_TEST_MAX 32
#define NS_DETAIL_LEN 120

static const char *ns_name[NS_TEST_MAX];
static int ns_ok[NS_TEST_MAX];
static char ns_detail[NS_TEST_MAX][NS_DETAIL_LEN];
static int ns_count;

static char ns_report[4096];
static int ns_report_len;

/* ---- module parameters (tested by insmod ... param_xxx=...) ---- */
static int param_int;
module_param(param_int, int, 0444);
MODULE_PARM_DESC(param_int, "test integer parameter (pass 42)");

static char *param_str = "unset";
module_param(param_str, charp, 0444);
MODULE_PARM_DESC(param_str, "test string parameter (pass hello)");

static bool param_bool;
module_param(param_bool, bool, 0444);
MODULE_PARM_DESC(param_bool, "test bool parameter (pass 1)");

/* ---- results ---- */
static void ns_record(const char *name, bool ok, const char *fmt, ...)
{
	va_list args;

	if (ns_count >= NS_TEST_MAX)
		return;
	ns_name[ns_count] = name;
	ns_ok[ns_count] = ok ? 1 : 0;
	va_start(args, fmt);
	vsnprintf(ns_detail[ns_count], NS_DETAIL_LEN, fmt, args);
	va_end(args);
	ns_count++;
}

static void ns_build_report(void)
{
	int i, pass = 0;
	int off = 0;

	for (i = 0; i < ns_count; i++) {
		int n;

		if (ns_ok[i])
			pass++;
		n = scnprintf(ns_report + off, sizeof(ns_report) - off,
			      "[%02d] %-26s : %s  %s\n",
			      i + 1, ns_name[i],
			      ns_ok[i] ? "PASS" : "FAIL", ns_detail[i]);
		if (n <= 0)
			break;
		off += n;
		if (off >= (int)sizeof(ns_report) - 1)
			break;
	}
	ns_report_len = scnprintf(ns_report + off, sizeof(ns_report) - off,
				  "SUMMARY: %d/%d PASS, built for %s\n",
				  pass, ns_count, UTS_RELEASE);
	ns_report_len += off;
}

/* ---- procfs / misc device read ---- */
static ssize_t ns_read(struct file *file, char __user *buf, size_t count,
		       loff_t *ppos)
{
	return simple_read_from_buffer(buf, count, ppos, ns_report,
				       ns_report_len);
}

static const struct file_operations ns_fops = {
	.owner = THIS_MODULE,
	.read = ns_read,
};

static struct proc_dir_entry *ns_proc;
static struct miscdevice ns_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "nekocl_selftest",
	.fops = &ns_fops,
	.mode = 0444,
};

/* ---- sysfs ---- */
static struct kobject *ns_kobj;

static ssize_t ns_summary_show(struct kobject *kobj,
			       struct kobj_attribute *attr, char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%s", ns_report);
}

static struct kobj_attribute ns_summary_attr =
	__ATTR(summary, 0444, ns_summary_show, NULL);

/* ---- workqueue / timer ---- */
static DECLARE_COMPLETION(ns_work_done);
static DECLARE_COMPLETION(ns_timer_done);
static bool ns_work_hit;
static bool ns_timer_hit;

static void ns_work_fn(struct work_struct *work)
{
	ns_work_hit = true;
	complete(&ns_work_done);
}

static struct work_struct ns_work;
static struct workqueue_struct *ns_wq;

static void ns_timer_fn(struct timer_list *t)
{
	ns_timer_hit = true;
	complete(&ns_timer_done);
}

static struct timer_list ns_timer;

/* ---- kprobe based symbol lookup (does not depend on the export of
 * kallsyms_lookup_name; kprobe resolves it for us) ---- */
static unsigned long (*ns_kln)(const char *name);
static unsigned long ns_kln_addr;

static void ns_probe_symbols(void)
{
	static const char *cands[] = { "kallsyms_lookup_name", "printk",
				       "vfs_read", "schedule" };
	int i;
	struct kprobe kp;

	memset(&kp, 0, sizeof(kp));
	ns_kln_addr = 0;
	for (i = 0; i < ARRAY_SIZE(cands); i++) {
		kp.symbol_name = cands[i];
		if (register_kprobe(&kp) == 0) {
			ns_kln_addr = (unsigned long)kp.addr;
			unregister_kprobe(&kp);
			ns_record("kprobe_register", true,
				  "symbol %s at 0x%lx", cands[i], ns_kln_addr);
			if (i == 0)
				ns_kln = (unsigned long (*)(const char *))
					 ns_kln_addr;
			return;
		}
		memset(&kp, 0, sizeof(kp));
	}
	ns_record("kprobe_register", false, "none of the probe symbols resolved");
}

/* ---- init ---- */
static int __init ns_init(void)
{
	void *p;
	u64 t0, t1;
	long rc;

	pr_info("nekocl_selftest: loading (built for %s)\n", UTS_RELEASE);

	ns_record("printk", true, "pr_info reached dmesg");

	ns_record("param_int", param_int == 42, "value=%d (expect 42)",
		  param_int);
	ns_record("param_str", strcmp(param_str, "hello") == 0,
		  "value='%s' (expect hello)", param_str);
	ns_record("param_bool", param_bool, "value=%d (expect 1)",
		  param_bool);

	p = kmalloc(4096, GFP_KERNEL);
	if (p) {
		memset(p, 0xA5, 4096);
		ns_record("kmalloc", ((u8 *)p)[4095] == 0xA5,
			  "4096 bytes at 0x%lx", (unsigned long)p);
		kfree(p);
	} else {
		ns_record("kmalloc", false, "kmalloc returned NULL");
	}

	p = vmalloc(8192);
	if (p) {
		memset(p, 0x5A, 8192);
		ns_record("vmalloc", ((u8 *)p)[8191] == 0x5A,
			  "8192 bytes at 0x%lx", (unsigned long)p);
		vfree(p);
	} else {
		ns_record("vmalloc", false, "vmalloc returned NULL");
	}

	t0 = ktime_get_ns();
	msleep(5);
	t1 = ktime_get_ns();
	ns_record("ktime", t1 > t0, "delta=%llu ns", t1 - t0);
	ns_record("jiffies", jiffies != 0, "jiffies=%lu HZ=%d",
		  jiffies, HZ);
	ns_record("current_task", current != NULL, "pid=%d comm=%s",
		  current->pid, current->comm);

	ns_probe_symbols();
	if (ns_kln) {
		unsigned long a = ns_kln("printk");
		unsigned long b = ns_kln("do_exit");

		ns_record("kallsyms_lookup", a && b,
			  "printk=0x%lx do_exit=0x%lx", a, b);
	} else {
		ns_record("kallsyms_lookup", false,
			  "kallsyms_lookup_name unavailable");
	}

	ns_proc = proc_create("nekocl_selftest", 0444, NULL, &ns_fops);
	ns_record("procfs", ns_proc != NULL, "/proc/nekocl_selftest");

	rc = misc_register(&ns_misc);
	if (rc == 0)
		ns_record("misc_device", true, "/dev/nekocl_selftest");
	else
		ns_record("misc_device", false, "misc_register rc=%ld", rc);

	ns_kobj = kobject_create_and_add("nekocl_selftest", kernel_kobj);
	if (ns_kobj && sysfs_create_file(ns_kobj, &ns_summary_attr.attr) == 0) {
		ns_record("sysfs", true, "/sys/kernel/nekocl_selftest/summary");
	} else {
		ns_record("sysfs", false, "kobject/sysfs creation failed");
		if (ns_kobj) {
			kobject_put(ns_kobj);
			ns_kobj = NULL;
		}
	}

	ns_wq = create_singlethread_workqueue("nekocl_selftest_wq");
	if (ns_wq) {
		INIT_WORK(&ns_work, ns_work_fn);
		queue_work(ns_wq, &ns_work);
		wait_for_completion_timeout(&ns_work_done, HZ / 2);
		flush_workqueue(ns_wq);
		destroy_workqueue(ns_wq);
		ns_wq = NULL;
		ns_record("workqueue", ns_work_hit, "work ran=%d", ns_work_hit);
	} else {
		ns_record("workqueue", false, "create_singlethread_workqueue failed");
	}

	timer_setup(&ns_timer, ns_timer_fn, 0);
	mod_timer(&ns_timer, jiffies + msecs_to_jiffies(10));
	wait_for_completion_timeout(&ns_timer_done, HZ / 2);
	del_timer_sync(&ns_timer);
	ns_record("timer", ns_timer_hit, "timer fired=%d", ns_timer_hit);

	ns_record("module_refcount", module_refcount(THIS_MODULE) >= 1,
		  "refcount=%d", module_refcount(THIS_MODULE));

	ns_build_report();
	pr_info("nekocl_selftest: loaded, %d checks recorded\n", ns_count);
	pr_info("nekocl_selftest: read /proc/nekocl_selftest for the full report\n");
	return 0;
}

/* ---- exit ---- */
static void __exit ns_exit(void)
{
	pr_info("nekocl_selftest: exit, unloading (report had %d checks)\n",
		ns_count);

	if (ns_proc) {
		proc_remove(ns_proc);
		ns_proc = NULL;
	}
	misc_deregister(&ns_misc);
	if (ns_kobj) {
		sysfs_remove_file(ns_kobj, &ns_summary_attr.attr);
		kobject_put(ns_kobj);
		ns_kobj = NULL;
	}
	del_timer_sync(&ns_timer);
	pr_info("nekocl_selftest: unloaded cleanly\n");
}

module_init(ns_init);
module_exit(ns_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("cvby (Neko-CL)");
MODULE_DESCRIPTION("Neko-CL 5.4 kernel module capability self-test");
MODULE_VERSION("1.0");
