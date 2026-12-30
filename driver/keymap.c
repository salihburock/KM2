// SPDX-License-Identifier: GPL-2.0
/*
 * keymap - remap taps, double taps and holds of the volume keys in the kernel.
 *
 * An input filter sits in front of evdev, so Android never sees a press that
 * was turned into something else. Nothing polls: between key presses there is
 * no timer, no thread and no wakeup.
 *
 *   key pressed -> swallowed, hold timer starts
 *     released early  -> tap    (default: the original key is sent)
 *     pressed twice   -> double
 *     timer expires   -> hold   (default: the original key is held down)
 *     power or another volume key joins in -> original key is sent at once,
 *       so screenshot and other button combinations keep working
 *
 * Original keys are re-sent through a separate virtual input device, because
 * the input core ignores a second "down" for a key that is already down.
 *
 * Actions: torch and key are done here. "run" only hands a number to whoever
 * reads /dev/keymap; the kernel never sees or executes a command line.
 *
 * Writing /dev/keymap (one write() = one complete, all-or-nothing request):
 *   enable 0|1
 *   screen <n>                      Android display state, 2 = on
 *   config                          followed by any of these lines:
 *     hold_ms <100-3000>
 *     double_ms <100-1000>
 *     torch <0-255> <0-255>         brightness of the two torch LEDs
 *     vibrate 0|1
 *     map <keycode> tap|double|hold on|off|any none|torch|key|run [arg]
 *
 * Reading /dev/keymap: one number per line. 0 = vibrate, others = run <arg>.
 *
 * Porting to another phone: see the "buttons", "torch_leds" and "torch_switch"
 * parameters. Only buttons that are part of the phone are used, so a USB or
 * Bluetooth keyboard cannot trigger a bind by borrowing a button's name.
 */
#define pr_fmt(fmt) "keymap: " fmt

#include <linux/device.h>
#include <linux/fs.h>
#include <linux/hrtimer.h>
#include <linux/input.h>
#include <linux/kfifo.h>
#include <linux/ktime.h>
#include <linux/leds.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

/* Exported for LED drivers, but only declared in drivers/leds/leds.h. */
extern struct rw_semaphore leds_list_lock;
extern struct list_head leds_list;

#define KM_MAX_WRITE	2048
#define KM_SCREEN_ON	2	/* android.view.Display.STATE_ON */

enum km_gesture { KM_TAP, KM_DOUBLE, KM_HOLD, KM_GESTURES };
enum km_action { KM_DEFAULT, KM_NONE, KM_TORCH, KM_KEY, KM_RUN };

enum km_state {
	KM_IDLE,	/* up, or down and left alone */
	KM_PRESSED,	/* down and swallowed, tap or hold not decided yet */
	KM_WAIT2,	/* released, a second tap may follow */
	KM_FIRED,	/* action done, swallow until release */
	KM_FORWARD,	/* original key is held down on the virtual device */
};

struct km_map {
	u8 action;
	u16 arg;
};

struct km_config {
	unsigned int hold_ms;
	unsigned int double_ms;
	unsigned int torch[2];
	unsigned int vibrate;
	/* [key][gesture][screen on] */
	struct km_map map[2][KM_GESTURES][2];
};

struct km_key {
	unsigned int code;
	unsigned int idx;
	enum km_state state;
	bool down;
	bool scr;		/* screen state when the press started */
	ktime_t deadline;
	struct hrtimer timer;
};

struct km_op {
	u8 action;		/* KM_KEY or KM_TORCH */
	u8 value;
	u16 code;
	ktime_t due;
};

static const char * const km_gesture_names[] = { "tap", "double", "hold" };
static const char * const km_action_names[] = {
	"default", "none", "torch", "key", "run"
};

/* Everything the virtual device is able to send. */
static const u16 km_out_keys[] = {
	KEY_VOLUMEUP, KEY_VOLUMEDOWN, KEY_MUTE, KEY_HOME, KEY_BACK,
	KEY_APPSELECT, KEY_PLAYPAUSE, KEY_NEXTSONG, KEY_PREVIOUSSONG,
	KEY_STOPCD, KEY_CAMERA, KEY_SEARCH, KEY_SYSRQ, KEY_SLEEP, KEY_WAKEUP,
	KEY_BRIGHTNESSDOWN, KEY_BRIGHTNESSUP, KEY_VOICECOMMAND, KEY_ASSISTANT,
};

static struct {
	spinlock_t lock;	/* protects everything up to the blank line */
	struct km_config cfg;
	struct km_key keys[2];
	bool enabled;
	bool screen_on;
	bool power_down;
	bool listener;
	DECLARE_KFIFO(events, char, 256);
	DECLARE_KFIFO(ops, struct km_op, 64);
	u64 n_events, n_swallowed, filter_ns, filter_max_ns;
	u64 n_fired[KM_GESTURES], n_dropped;
	u64 n_torch, torch_ns, torch_last_ns, torch_max_ns;

	struct input_dev *vdev;
	struct workqueue_struct *wq;
	struct work_struct work;
	struct wakeup_source *ws;
	wait_queue_head_t wait;
} km;

static char *buttons[4] = { "gpio-keys", "qpnp_pon" };
static unsigned int n_buttons = 2;
module_param_array(buttons, charp, &n_buttons, 0444);
MODULE_PARM_DESC(buttons, "Names of the input devices with the volume and power keys");

static char *torch_leds[2] = { "led:torch_0", "led:torch_1" };
module_param_array(torch_leds, charp, NULL, 0444);
MODULE_PARM_DESC(torch_leds, "Names of the torch LEDs");

static char *torch_switch = "led:switch_2";
module_param(torch_switch, charp, 0444);
MODULE_PARM_DESC(torch_switch, "Name of the LED that switches the torch LEDs on");

static bool allow_virtual;
module_param(allow_virtual, bool, 0444);
MODULE_PARM_DESC(allow_virtual, "Accept buttons that are not built in (only for tests)");

/* ---- output, process context ------------------------------------------- */

/* Caller holds leds_list_lock. */
static struct led_classdev *km_find_led(const char *name)
{
	struct led_classdev *led;

	list_for_each_entry(led, &leds_list, node)
		if (led->name && !strcmp(led->name, name))
			return led;
	return NULL;
}

static void km_toggle_torch(ktime_t due)
{
	struct led_classdev *sw, *led;
	unsigned int level[2], i;
	unsigned long flags;
	u64 ns;

	spin_lock_irqsave(&km.lock, flags);
	level[0] = km.cfg.torch[0];
	level[1] = km.cfg.torch[1];
	spin_unlock_irqrestore(&km.lock, flags);

	/* The list lock also keeps the LEDs from being unregistered. */
	down_read(&leds_list_lock);
	sw = km_find_led(torch_switch);
	if (!sw) {
		up_read(&leds_list_lock);
		pr_warn_ratelimited("no LED named %s\n", torch_switch);
		return;
	}
	if (sw->brightness) {
		/* Also turns off a torch that Android turned on. */
		led_set_brightness(sw, LED_OFF);
	} else {
		for (i = 0; i < 2; i++) {
			led = km_find_led(torch_leds[i]);
			if (led)
				led_set_brightness(led, level[i]);
		}
		led_set_brightness(sw, LED_FULL);
	}
	up_read(&leds_list_lock);

	ns = ktime_to_ns(ktime_sub(ktime_get(), due));
	spin_lock_irqsave(&km.lock, flags);
	km.n_torch++;
	km.torch_ns += ns;
	km.torch_last_ns = ns;
	km.torch_max_ns = max(km.torch_max_ns, ns);
	spin_unlock_irqrestore(&km.lock, flags);
}

static void km_work(struct work_struct *work)
{
	unsigned long flags;
	struct km_op op;
	bool got;

	for (;;) {
		spin_lock_irqsave(&km.lock, flags);
		got = kfifo_get(&km.ops, &op);
		spin_unlock_irqrestore(&km.lock, flags);
		if (!got)
			return;

		if (op.action == KM_TORCH) {
			km_toggle_torch(op.due);
		} else {
			input_report_key(km.vdev, op.code, op.value);
			input_sync(km.vdev);
		}
	}
}

/* ---- decisions, called with km.lock held ------------------------------- */

static void km_queue(enum km_action action, u16 code, u8 value)
{
	struct km_op op = {
		.action = action, .code = code, .value = value,
		.due = ktime_get(),
	};

	if (!kfifo_put(&km.ops, op))
		km.n_dropped++;
	queue_work(km.wq, &km.work);
}

static void km_notify(unsigned int id)
{
	char buf[8];
	int len = scnprintf(buf, sizeof(buf), "%u\n", id);

	/* Whole lines only, or the reader would run the wrong number. */
	if (!km.listener)
		return;
	if (kfifo_avail(&km.events) < len) {
		km.n_dropped++;
		return;
	}
	kfifo_in(&km.events, buf, len);
	wake_up_interruptible(&km.wait);
}

static const struct km_map *km_usable(struct km_key *k, enum km_gesture g,
				      bool scr)
{
	const struct km_map *m = &km.cfg.map[k->idx][g][scr];

	if (m->action == KM_DEFAULT)
		return NULL;
	/* Nobody there to run it: keep the button's normal behaviour. */
	if (m->action == KM_RUN && !km.listener)
		return NULL;
	return m;
}

static void km_fire(const struct km_map *m, enum km_gesture g)
{
	km.n_fired[g]++;
	__pm_wakeup_event(km.ws, 2000);

	if (km.cfg.vibrate && g != KM_TAP && m->action != KM_NONE)
		km_notify(0);

	switch (m->action) {
	case KM_TORCH:
		km_queue(KM_TORCH, 0, 0);
		break;
	case KM_KEY:
		km_queue(KM_KEY, m->arg, 1);
		km_queue(KM_KEY, m->arg, 0);
		break;
	case KM_RUN:
		km_notify(m->arg);
		break;
	}
}

static void km_tap(struct km_key *k)
{
	const struct km_map *m = km_usable(k, KM_TAP, k->scr);

	if (m) {
		km_fire(m, KM_TAP);
		return;
	}
	km_queue(KM_KEY, k->code, 1);
	km_queue(KM_KEY, k->code, 0);
}

static void km_arm(struct km_key *k, unsigned int ms)
{
	k->deadline = ktime_add_ms(ktime_get(), ms);
	hrtimer_start(&k->timer, k->deadline, HRTIMER_MODE_ABS);
	__pm_wakeup_event(km.ws, ms + 500);
}

/*
 * Something else happened while a key was undecided: stop guessing and send
 * the original. Returns true if another key is held down as itself, meaning
 * that a press arriving now belongs to a combination.
 */
static bool km_settle_others(struct km_key *self)
{
	bool combo = false;
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(km.keys); i++) {
		struct km_key *k = &km.keys[i];

		if (k == self)
			continue;
		if (k->state == KM_PRESSED) {
			hrtimer_try_to_cancel(&k->timer);
			k->state = KM_FORWARD;
			km_queue(KM_KEY, k->code, 1);
		} else if (k->state == KM_WAIT2) {
			hrtimer_try_to_cancel(&k->timer);
			k->state = KM_IDLE;
			km_tap(k);
		}
		if (k->down && (k->state == KM_FORWARD || k->state == KM_IDLE))
			combo = true;
	}
	return combo;
}

static bool km_press(struct km_key *k)
{
	const struct km_map *m;
	bool combo;

	k->down = true;
	if (k->state == KM_WAIT2) {
		hrtimer_try_to_cancel(&k->timer);
		k->state = KM_FIRED;
		m = km_usable(k, KM_DOUBLE, k->scr);
		if (m)
			km_fire(m, KM_DOUBLE);
		return true;
	}
	if (k->state != KM_IDLE)
		return true;

	combo = km_settle_others(k);
	if (combo || km.power_down || !km.enabled)
		return false;

	k->scr = km.screen_on;
	if (!km_usable(k, KM_TAP, k->scr) && !km_usable(k, KM_DOUBLE, k->scr) &&
	    !km_usable(k, KM_HOLD, k->scr))
		return false;

	k->state = KM_PRESSED;
	km_arm(k, km.cfg.hold_ms);
	return true;
}

static bool km_release(struct km_key *k)
{
	k->down = false;
	switch (k->state) {
	case KM_IDLE:
		return false;
	case KM_PRESSED:
		hrtimer_try_to_cancel(&k->timer);
		if (km_usable(k, KM_DOUBLE, k->scr)) {
			k->state = KM_WAIT2;
			km_arm(k, km.cfg.double_ms);
		} else {
			k->state = KM_IDLE;
			km_tap(k);
		}
		return true;
	case KM_FORWARD:
		k->state = KM_IDLE;
		km_queue(KM_KEY, k->code, 0);
		return true;
	case KM_FIRED:
		k->state = KM_IDLE;
		return true;
	case KM_WAIT2:
		return true;
	}
	return false;
}

static enum hrtimer_restart km_timer(struct hrtimer *timer)
{
	struct km_key *k = container_of(timer, struct km_key, timer);
	const struct km_map *m;
	unsigned long flags;

	spin_lock_irqsave(&km.lock, flags);
	/* Lost a race against a release and was armed again: not our turn. */
	if (ktime_before(ktime_get(), k->deadline))
		goto out;

	if (k->state == KM_PRESSED) {
		m = km_usable(k, KM_HOLD, k->scr);
		if (m) {
			k->state = KM_FIRED;
			km_fire(m, KM_HOLD);
		} else {
			k->state = KM_FORWARD;
			km_queue(KM_KEY, k->code, 1);
		}
	} else if (k->state == KM_WAIT2) {
		k->state = KM_IDLE;
		km_tap(k);
	}
out:
	spin_unlock_irqrestore(&km.lock, flags);
	return HRTIMER_NORESTART;
}

/* ---- input filter, atomic context -------------------------------------- */

static bool km_filter(struct input_handle *handle, unsigned int type,
		      unsigned int code, int value)
{
	unsigned long flags;
	bool swallow = false;
	unsigned int i;
	u64 t0, ns;

	if (type != EV_KEY)
		return false;

	t0 = ktime_get_ns();
	spin_lock_irqsave(&km.lock, flags);
	if (code == KEY_POWER) {
		if (value != 2)
			km.power_down = value;
		if (value == 1)
			km_settle_others(NULL);
	}
	for (i = 0; i < ARRAY_SIZE(km.keys); i++) {
		struct km_key *k = &km.keys[i];

		if (k->code != code)
			continue;
		if (value == 2)
			swallow = k->state != KM_IDLE;
		else
			swallow = value ? km_press(k) : km_release(k);
	}
	km.n_events++;
	km.n_swallowed += swallow;
	ns = ktime_get_ns() - t0;
	km.filter_ns += ns;
	km.filter_max_ns = max(km.filter_max_ns, ns);
	spin_unlock_irqrestore(&km.lock, flags);
	return swallow;
}

/*
 * Any keyboard can call itself "gpio-keys". Real buttons hang off a platform
 * device; USB and Bluetooth devices and those made with uinput never do.
 */
static bool km_built_in(struct input_dev *dev)
{
	return dev->dev.parent && dev->dev.parent->bus == &platform_bus_type;
}

static bool km_match(struct input_handler *handler, struct input_dev *dev)
{
	unsigned int i;

	if (!dev->name)
		return false;
	for (i = 0; i < n_buttons; i++) {
		if (strcmp(dev->name, buttons[i]))
			continue;
		if (km_built_in(dev) || allow_virtual)
			return true;
		pr_warn("ignoring %s, it is not a built-in button\n",
			dev->name);
	}
	return false;
}

static int km_connect(struct input_handler *handler, struct input_dev *dev,
		      const struct input_device_id *id)
{
	struct input_handle *handle;
	int ret;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;
	handle->dev = dev;
	handle->handler = handler;
	handle->name = "keymap";

	ret = input_register_handle(handle);
	if (ret)
		goto err_free;
	ret = input_open_device(handle);
	if (ret)
		goto err_unregister;
	pr_info("watching %s\n", dev->name);
	return 0;

err_unregister:
	input_unregister_handle(handle);
err_free:
	kfree(handle);
	return ret;
}

static void km_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id km_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_KEY) },
	},
	{ }
};

static struct input_handler km_handler = {
	.name = "keymap",
	.filter = km_filter,
	.match = km_match,
	.connect = km_connect,
	.disconnect = km_disconnect,
	.id_table = km_ids,
};

/* ---- /dev/keymap ------------------------------------------------------- */

static bool km_can_send(unsigned int code)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(km_out_keys); i++)
		if (km_out_keys[i] == code)
			return true;
	return false;
}

static int km_parse_map(struct km_config *cfg, const char *line)
{
	char gesture[8], when[8], action[8];
	unsigned int code, arg = 0, i;
	int g, a, n;

	n = sscanf(line, "map %u %7s %7s %7s %u", &code, gesture, when, action,
		   &arg);
	if (n < 4)
		return -EINVAL;
	g = match_string(km_gesture_names, KM_GESTURES, gesture);
	a = match_string(km_action_names, ARRAY_SIZE(km_action_names), action);
	if (g < 0 || a < 0)
		return -EINVAL;
	if (a == KM_KEY && (n != 5 || !km_can_send(arg)))
		return -EINVAL;
	if (a == KM_RUN && (n != 5 || arg < 1 || arg > 999))
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(km.keys); i++) {
		struct km_map m = { .action = a, .arg = arg };

		if (km.keys[i].code != code)
			continue;
		if (!strcmp(when, "any")) {
			cfg->map[i][g][0] = m;
			cfg->map[i][g][1] = m;
		} else if (!strcmp(when, "on")) {
			cfg->map[i][g][1] = m;
		} else if (!strcmp(when, "off")) {
			cfg->map[i][g][0] = m;
		} else {
			return -EINVAL;
		}
		return 0;
	}
	return -EINVAL;
}

static int km_parse_config(struct km_config *cfg, char *text)
{
	char *line;
	int ret;

	while ((line = strsep(&text, "\n"))) {
		if (!*line)
			continue;
		if (!strncmp(line, "map ", 4)) {
			ret = km_parse_map(cfg, line);
			if (ret)
				return ret;
		} else if (sscanf(line, "hold_ms %u", &cfg->hold_ms) != 1 &&
			   sscanf(line, "double_ms %u", &cfg->double_ms) != 1 &&
			   sscanf(line, "vibrate %u", &cfg->vibrate) != 1 &&
			   sscanf(line, "torch %u %u", &cfg->torch[0],
				  &cfg->torch[1]) != 2) {
			return -EINVAL;
		}
	}
	if (cfg->hold_ms < 100 || cfg->hold_ms > 3000 ||
	    cfg->double_ms < 100 || cfg->double_ms > 1000 ||
	    cfg->torch[0] > 255 || cfg->torch[1] > 255 || cfg->vibrate > 1)
		return -EINVAL;
	return 0;
}

static void km_default_config(struct km_config *cfg)
{
	memset(cfg, 0, sizeof(*cfg));
	cfg->hold_ms = 400;
	cfg->double_ms = 300;
	cfg->torch[0] = 50;
	cfg->torch[1] = 200;
}

static ssize_t km_write(struct file *file, const char __user *ubuf,
			size_t count, loff_t *ppos)
{
	struct km_config *cfg = NULL;
	unsigned long flags;
	unsigned int val;
	int ret = 0;
	char *buf;

	if (!count || count > KM_MAX_WRITE)
		return -EINVAL;
	buf = memdup_user_nul(ubuf, count);
	if (IS_ERR(buf))
		return PTR_ERR(buf);

	if (sscanf(buf, "screen %u", &val) == 1) {
		spin_lock_irqsave(&km.lock, flags);
		km.screen_on = val == KM_SCREEN_ON;
		spin_unlock_irqrestore(&km.lock, flags);
	} else if (sscanf(buf, "enable %u", &val) == 1 && val <= 1) {
		spin_lock_irqsave(&km.lock, flags);
		km.enabled = val;
		if (!val)
			km_settle_others(NULL);
		spin_unlock_irqrestore(&km.lock, flags);
	} else if (!strncmp(buf, "config\n", 7)) {
		cfg = kmalloc(sizeof(*cfg), GFP_KERNEL);
		if (!cfg) {
			ret = -ENOMEM;
			goto out;
		}
		km_default_config(cfg);
		ret = km_parse_config(cfg, buf + 7);
		if (ret)
			goto out;
		spin_lock_irqsave(&km.lock, flags);
		km_settle_others(NULL);
		km.cfg = *cfg;
		spin_unlock_irqrestore(&km.lock, flags);
	} else {
		ret = -EINVAL;
	}
out:
	kfree(cfg);
	kfree(buf);
	return ret ? ret : count;
}

static ssize_t km_read(struct file *file, char __user *ubuf, size_t count,
		       loff_t *ppos)
{
	unsigned long flags;
	char buf[64];
	size_t n;

	if (!count)
		return 0;
	for (;;) {
		spin_lock_irqsave(&km.lock, flags);
		n = kfifo_out(&km.events, buf, min(count, sizeof(buf)));
		spin_unlock_irqrestore(&km.lock, flags);
		if (n)
			return copy_to_user(ubuf, buf, n) ? -EFAULT : n;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(km.wait,
					     !kfifo_is_empty(&km.events)))
			return -ERESTARTSYS;
	}
}

static unsigned int km_poll(struct file *file, poll_table *wait)
{
	poll_wait(file, &km.wait, wait);
	return kfifo_is_empty(&km.events) ? 0 : POLLIN | POLLRDNORM;
}

static int km_open(struct inode *inode, struct file *file)
{
	unsigned long flags;
	int ret = 0;

	if (!(file->f_mode & FMODE_READ))
		return 0;
	/* One reader only, two would each get half of the events. */
	spin_lock_irqsave(&km.lock, flags);
	if (km.listener) {
		ret = -EBUSY;
	} else {
		km.listener = true;
		kfifo_reset(&km.events);
	}
	spin_unlock_irqrestore(&km.lock, flags);
	return ret;
}

static int km_close(struct inode *inode, struct file *file)
{
	unsigned long flags;

	if (file->f_mode & FMODE_READ) {
		spin_lock_irqsave(&km.lock, flags);
		km.listener = false;
		spin_unlock_irqrestore(&km.lock, flags);
	}
	return 0;
}

static const struct file_operations km_fops = {
	.owner = THIS_MODULE,
	.open = km_open,
	.release = km_close,
	.read = km_read,
	.write = km_write,
	.poll = km_poll,
	.llseek = no_llseek,
};

static ssize_t stats_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	unsigned long flags;
	ssize_t n;

	spin_lock_irqsave(&km.lock, flags);
	n = scnprintf(buf, PAGE_SIZE,
		"enabled %d\nscreen_on %d\nlistener %d\n"
		"events %llu\nswallowed %llu\n"
		"tap_actions %llu\ndouble_actions %llu\nhold_actions %llu\n"
		"dropped %llu\n"
		"filter_total_ns %llu\nfilter_max_ns %llu\n"
		"torch_toggles %llu\ntorch_total_ns %llu\n"
		"torch_last_ns %llu\ntorch_max_ns %llu\n",
		km.enabled, km.screen_on, km.listener,
		km.n_events, km.n_swallowed,
		km.n_fired[KM_TAP], km.n_fired[KM_DOUBLE], km.n_fired[KM_HOLD],
		km.n_dropped, km.filter_ns, km.filter_max_ns,
		km.n_torch, km.torch_ns, km.torch_last_ns, km.torch_max_ns);
	spin_unlock_irqrestore(&km.lock, flags);
	return n;
}
static DEVICE_ATTR_RO(stats);

static struct attribute *km_attrs[] = { &dev_attr_stats.attr, NULL };
ATTRIBUTE_GROUPS(km);

static struct miscdevice km_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "keymap",
	.fops = &km_fops,
	.groups = km_groups,
	.mode = 0600,
};

/* ---- load and unload --------------------------------------------------- */

static int __init km_init(void)
{
	static const unsigned int codes[] = { KEY_VOLUMEUP, KEY_VOLUMEDOWN };
	unsigned int i;
	int ret;

	spin_lock_init(&km.lock);
	init_waitqueue_head(&km.wait);
	INIT_KFIFO(km.events);
	INIT_KFIFO(km.ops);
	INIT_WORK(&km.work, km_work);
	km_default_config(&km.cfg);
	km.enabled = true;
	km.screen_on = true;
	for (i = 0; i < ARRAY_SIZE(codes); i++) {
		km.keys[i].code = codes[i];
		km.keys[i].idx = i;
		hrtimer_init(&km.keys[i].timer, CLOCK_MONOTONIC,
			     HRTIMER_MODE_ABS);
		km.keys[i].timer.function = km_timer;
	}

	km.wq = alloc_ordered_workqueue("keymap", WQ_HIGHPRI);
	if (!km.wq)
		return -ENOMEM;
	km.ws = wakeup_source_register(NULL, "keymap");
	if (!km.ws) {
		ret = -ENOMEM;
		goto err_wq;
	}

	km.vdev = input_allocate_device();
	if (!km.vdev) {
		ret = -ENOMEM;
		goto err_ws;
	}
	km.vdev->name = "keymap-virtual";
	km.vdev->id.bustype = BUS_VIRTUAL;
	for (i = 0; i < ARRAY_SIZE(km_out_keys); i++)
		input_set_capability(km.vdev, EV_KEY, km_out_keys[i]);
	ret = input_register_device(km.vdev);
	if (ret) {
		input_free_device(km.vdev);
		goto err_ws;
	}

	ret = misc_register(&km_misc);
	if (ret)
		goto err_vdev;
	ret = input_register_handler(&km_handler);
	if (ret)
		goto err_misc;
	pr_info("loaded\n");
	return 0;

err_misc:
	misc_deregister(&km_misc);
err_vdev:
	input_unregister_device(km.vdev);
err_ws:
	wakeup_source_unregister(km.ws);
err_wq:
	destroy_workqueue(km.wq);
	return ret;
}

static void __exit km_exit(void)
{
	unsigned int i;

	/* No new key events, then no timers, then no work, then the rest. */
	input_unregister_handler(&km_handler);
	misc_deregister(&km_misc);
	for (i = 0; i < ARRAY_SIZE(km.keys); i++)
		hrtimer_cancel(&km.keys[i].timer);
	destroy_workqueue(km.wq);
	/* Releases any key that is still held on the virtual device. */
	input_unregister_device(km.vdev);
	wakeup_source_unregister(km.ws);
	pr_info("unloaded\n");
}

module_init(km_init);
module_exit(km_exit);

MODULE_LICENSE("GPL v2");
MODULE_AUTHOR("salihburock");
MODULE_DESCRIPTION("Volume key remapper: tap, double tap and hold");
