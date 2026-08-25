// SPDX-License-Identifier: GPL-2.0-only
/* OnePlus SM8150 Elliptic Labs ultrasonic proximity transport. */

#include <dt-bindings/sound/qcom,q6dsp-lpass-ports.h>
#include <linux/firmware.h>
#include <linux/iio/events.h>
#include <linux/iio/iio.h>
#include <linux/input.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include "q6afe.h"

#define ELLIPTIC_MODULE_TX		0x0f010201
#define ELLIPTIC_EVENT_OPCODE		0x0ff10204
#define ELLIPTIC_PARAM_SET		2
#define ELLIPTIC_PARAM_SENSORHUB	16
#define ELLIPTIC_PARAM_DIAGNOSTICS	17
#define ELLIPTIC_DIAGNOSTICS_WORDS	112

#define ELLIPTIC_PSEUDO_RX		0x8001

#define ELLIPTIC_CONFIG_MICROPHONE_INDEX	4
#define ELLIPTIC_CONFIG_OPERATION_MODE	5
#define ELLIPTIC_CONFIG_LOG_LEVEL	12
#define ELLIPTIC_CONFIG_SUSPEND		32
#define ELLIPTIC_MICROPHONE_INDEX_MAX	7
#define ELLIPTIC_PROXIMITY_NEAR_RAW	2
/* How long after a read the sensor still counts as wanted. Consumers
 * poll it; iio-sensor-proxy does so every 700 ms. */
#define ELLIPTIC_DEMAND_TIMEOUT_MS	3000
#define ELLIPTIC_TRIGGER_ENGINE_VERSION	9
#define ELLIPTIC_TRIGGER_BUILD_BRANCH	13
#define ELLIPTIC_TRIGGER_DIAGNOSTICS	15
#define ELLIPTIC_TRIGGER_ENGINE_TAG	36
#define ELLIPTIC_CONFIG_EXTERNAL_EVENT	35
#define ELLIPTIC_PROXIMITY_MODE		699
#define ELLIPTIC_CALIBRATION_V2_SIZE	448
#define ELLIPTIC_CALIBRATION_V2_FIRMWARE \
	"qcom/sm8150/hotdog/elliptic_calibration_v2.bin"

struct q6elliptic_event {
	__le32 module_id;
	__le32 param_id;
	__le32 payload_size;
	u8 payload[];
} __packed;

struct q6elliptic {
	struct device *dev;
	struct q6afe_port *afe_port;
	struct input_dev *input;
	struct iio_dev *iio;
	/* Which IIO threshold directions a consumer asked to be told about. */
	bool event_rising;
	bool event_falling;
	/* Serializes sysfs enable/disable and remove rollback. */
	struct mutex lock;
	bool enabled;
	bool engine_enabled;
	bool pseudo_rx_started;
	bool info_triggered;
	bool external_event_sent;
	/* Protects APR event counters and the diagnostics snapshot. */
	spinlock_t event_stats_lock;
	u32 event_count;
	u32 last_event_param;
	u32 last_event_size;
	u32 diagnostics[ELLIPTIC_DIAGNOSTICS_WORDS];
	u32 diagnostics_words;
	s32 operation_mode;
	s32 microphone_index;
	/* When in_proximity_raw was last read, so userspace can tell that
	 * somebody actually wants this sensor and bring the ultrasound
	 * audio path up for them. */
	unsigned long last_read;
	int state;
};

static int q6elliptic_disable(struct q6elliptic *elliptic);

static int q6elliptic_set_data(struct q6elliptic *elliptic,
			       const void *data, size_t size)
{
	return q6afe_port_set_vendor_param(elliptic->afe_port, data,
					   ELLIPTIC_PARAM_SET,
					   ELLIPTIC_MODULE_TX, size);
}

static int q6elliptic_set_parameter(struct q6elliptic *elliptic,
				    const s32 *values, size_t count)
{
	return q6elliptic_set_data(elliptic, values,
				   count * sizeof(*values));
}

static int q6elliptic_set_engine(struct q6elliptic *elliptic, bool enable)
{
	const s32 command[4] = { enable, 0, 0, 0 };

	return q6elliptic_set_parameter(elliptic, command,
					ARRAY_SIZE(command));
}

static int q6elliptic_ramp_down(struct q6elliptic *elliptic)
{
	const s32 command[4] = { -1, 0, 0, 0 };

	return q6elliptic_set_parameter(elliptic, command,
					ARRAY_SIZE(command));
}

static int q6elliptic_set_config(struct q6elliptic *elliptic, s32 type,
				 s32 value)
{
	const s32 command[3] = { type, value, 0 };

	return q6elliptic_set_parameter(elliptic, command,
					ARRAY_SIZE(command));
}

static int q6elliptic_trigger_engine_info(struct q6elliptic *elliptic)
{
	static const s32 triggers[] = {
		ELLIPTIC_TRIGGER_ENGINE_VERSION,
		ELLIPTIC_TRIGGER_BUILD_BRANCH,
		ELLIPTIC_TRIGGER_ENGINE_TAG,
	};
	int ret;
	size_t i;

	for (i = 0; i < ARRAY_SIZE(triggers); i++) {
		ret = q6elliptic_set_config(elliptic, triggers[i], 0);
		if (ret)
			return ret;
	}
	elliptic->info_triggered = true;
	return 0;
}

static int q6elliptic_load_calibration(struct q6elliptic *elliptic)
{
	const struct firmware *firmware;
	int ret;

	ret = request_firmware_direct(&firmware,
				      ELLIPTIC_CALIBRATION_V2_FIRMWARE,
				      elliptic->dev);
	if (ret)
		return dev_err_probe(elliptic->dev, ret,
				     "failed to load Elliptic calibration\n");
	if (firmware->size != ELLIPTIC_CALIBRATION_V2_SIZE) {
		dev_err(elliptic->dev,
			"invalid Elliptic calibration size: %zu\n",
			firmware->size);
		ret = -EINVAL;
		goto release;
	}

	ret = q6elliptic_set_data(elliptic, firmware->data, firmware->size);
release:
	release_firmware(firmware);
	return ret;
}

static void q6elliptic_event(const void *data, size_t data_size, void *priv)
{
	const struct q6elliptic_event *event = data;
	struct q6elliptic *elliptic = priv;
	unsigned long flags;
	u32 param_id;
	u32 payload_size;
	u32 diagnostics_size;
	enum iio_event_direction dir;
	bool near;

	if (data_size < sizeof(*event))
		return;
	if (le32_to_cpu(event->module_id) != ELLIPTIC_MODULE_TX)
		return;

	payload_size = le32_to_cpu(event->payload_size) & 0xffff;
	if (payload_size > data_size - sizeof(*event))
		return;
	param_id = le32_to_cpu(event->param_id);
	spin_lock_irqsave(&elliptic->event_stats_lock, flags);
	elliptic->last_event_param = param_id;
	elliptic->last_event_size = payload_size;
	elliptic->event_count++;
	if (param_id == ELLIPTIC_PARAM_DIAGNOSTICS) {
		diagnostics_size = min_t(u32, payload_size,
					 sizeof(elliptic->diagnostics));
		memcpy(elliptic->diagnostics, event->payload,
		       diagnostics_size);
		elliptic->diagnostics_words = diagnostics_size / sizeof(u32);
	}
	spin_unlock_irqrestore(&elliptic->event_stats_lock, flags);
	if (param_id != ELLIPTIC_PARAM_SENSORHUB || !payload_size)
		return;

	/* OxygenOS uses zero for near and non-zero for far. */
	near = event->payload[0] == 0;
	WRITE_ONCE(elliptic->state, near ? 1 : 0);
	input_event(elliptic->input, EV_MSC, MSC_RAW, near ? 1 : 0);
	input_sync(elliptic->input);

	/* IIO_UNMOD_EVENT_CODE does not parenthesise its parameters, so the
	 * direction has to arrive as a single token or the ternary is torn
	 * apart across the shift inside the macro. */
	dir = near ? IIO_EV_DIR_RISING : IIO_EV_DIR_FALLING;
	if (near ? READ_ONCE(elliptic->event_rising)
		 : READ_ONCE(elliptic->event_falling))
		iio_push_event(elliptic->iio,
			       IIO_UNMOD_EVENT_CODE(IIO_PROXIMITY, 0,
						    IIO_EV_TYPE_THRESH, dir),
			       iio_get_time_ns(elliptic->iio));
}

static const struct iio_event_spec q6elliptic_event_spec[] = {
	{
		.type = IIO_EV_TYPE_THRESH,
		.dir = IIO_EV_DIR_RISING,
		.mask_separate = BIT(IIO_EV_INFO_ENABLE),
	},
	{
		.type = IIO_EV_TYPE_THRESH,
		.dir = IIO_EV_DIR_FALLING,
		.mask_separate = BIT(IIO_EV_INFO_ENABLE),
	},
};

static const struct iio_chan_spec q6elliptic_channels[] = {
	{
		.type = IIO_PROXIMITY,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.event_spec = q6elliptic_event_spec,
		.num_event_specs = ARRAY_SIZE(q6elliptic_event_spec),
	},
};

static struct q6elliptic *q6elliptic_from_iio(struct iio_dev *indio_dev)
{
	return *(struct q6elliptic **)iio_priv(indio_dev);
}

static int q6elliptic_read_raw(struct iio_dev *indio_dev,
			       struct iio_chan_spec const *chan,
			       int *val, int *val2, long mask)
{
	struct q6elliptic *elliptic = q6elliptic_from_iio(indio_dev);
	int state;

	if (mask != IIO_CHAN_INFO_RAW || chan->type != IIO_PROXIMITY)
		return -EINVAL;

	/* Record the read even when there is nothing to report: a consumer
	 * polling an unarmed sensor is exactly the signal that the path
	 * should be armed. */
	WRITE_ONCE(elliptic->last_read, jiffies);

	/* The engine only reports while the ultrasound audio path is armed.
	 * Until it has said something, there is no state to report, and
	 * answering "far" would be indistinguishable from a real reading. */
	state = READ_ONCE(elliptic->state);
	if (state < 0)
		return -EAGAIN;
	/* A proximity channel is a magnitude, not a boolean, and consumers
	 * threshold it with hysteresis either side of a near level. Reporting
	 * 1 for near leaves no headroom: iio-sensor-proxy scales the level by
	 * 1.1 before comparing, so 1 > 1.1 is never true and the sensor reads
	 * far forever. Two is the smallest value that clears the upper mark
	 * while zero stays under the lower one. */
	*val = state ? ELLIPTIC_PROXIMITY_NEAR_RAW : 0;
	return IIO_VAL_INT;
}

static int q6elliptic_read_event_config(struct iio_dev *indio_dev,
					const struct iio_chan_spec *chan,
					enum iio_event_type type,
					enum iio_event_direction dir)
{
	struct q6elliptic *elliptic = q6elliptic_from_iio(indio_dev);

	if (chan->type != IIO_PROXIMITY || type != IIO_EV_TYPE_THRESH)
		return -EINVAL;
	if (dir == IIO_EV_DIR_RISING)
		return READ_ONCE(elliptic->event_rising);
	if (dir == IIO_EV_DIR_FALLING)
		return READ_ONCE(elliptic->event_falling);
	return -EINVAL;
}

static int q6elliptic_write_event_config(struct iio_dev *indio_dev,
					 const struct iio_chan_spec *chan,
					 enum iio_event_type type,
					 enum iio_event_direction dir,
					 bool enable)
{
	struct q6elliptic *elliptic = q6elliptic_from_iio(indio_dev);

	if (chan->type != IIO_PROXIMITY || type != IIO_EV_TYPE_THRESH)
		return -EINVAL;
	if (dir == IIO_EV_DIR_RISING)
		WRITE_ONCE(elliptic->event_rising, enable);
	else if (dir == IIO_EV_DIR_FALLING)
		WRITE_ONCE(elliptic->event_falling, enable);
	else
		return -EINVAL;
	return 0;
}

static const struct iio_info q6elliptic_iio_info = {
	.read_raw = q6elliptic_read_raw,
	.read_event_config = q6elliptic_read_event_config,
	.write_event_config = q6elliptic_write_event_config,
};

static int q6elliptic_enable(struct q6elliptic *elliptic)
{
	unsigned long flags;
	int cleanup_ret;
	int ret;

	spin_lock_irqsave(&elliptic->event_stats_lock, flags);
	elliptic->event_count = 0;
	elliptic->last_event_param = 0;
	elliptic->last_event_size = 0;
	elliptic->diagnostics_words = 0;
	spin_unlock_irqrestore(&elliptic->event_stats_lock, flags);

	ret = q6elliptic_load_calibration(elliptic);
	if (ret)
		goto cleanup;

	ret = q6elliptic_set_config(elliptic,
				    ELLIPTIC_CONFIG_OPERATION_MODE,
				    elliptic->operation_mode);
	if (ret)
		goto cleanup;

	/* OxygenOS writes suspend and the microphone index on every boot,
	 * before the engine is enabled. Its driver cache starts at zero and
	 * only reaches the DSP when the control is written, so the engine is
	 * always told explicitly which channel to listen on. Leaving them
	 * unsent leaves the DSP on whatever its own defaults are, which is
	 * consistent with an engine that processes and reports diagnostics
	 * but never a proximity transition. */
	ret = q6elliptic_set_config(elliptic, ELLIPTIC_CONFIG_SUSPEND, 0);
	if (ret)
		goto cleanup;

	ret = q6elliptic_set_config(elliptic,
				    ELLIPTIC_CONFIG_MICROPHONE_INDEX,
				    elliptic->microphone_index);
	if (ret)
		goto cleanup;

	ret = q6elliptic_set_config(elliptic, ELLIPTIC_CONFIG_LOG_LEVEL, 4);
	if (ret)
		goto cleanup;
	if (!elliptic->info_triggered) {
		ret = q6elliptic_trigger_engine_info(elliptic);
		if (ret)
			goto cleanup;
	}

	ret = q6elliptic_set_engine(elliptic, true);
	if (ret)
		goto cleanup;
	elliptic->engine_enabled = true;

	ret = q6elliptic_set_config(elliptic,
				    ELLIPTIC_CONFIG_EXTERNAL_EVENT, 1);
	if (ret)
		goto cleanup;
	elliptic->external_event_sent = true;

	elliptic->enabled = true;
	WRITE_ONCE(elliptic->state, -1);
	return 0;

cleanup:
	cleanup_ret = q6elliptic_disable(elliptic);
	if (cleanup_ret)
		dev_err(elliptic->dev,
			"activation failed: %d, rollback failed: %d\n",
			ret, cleanup_ret);
	return ret;
}

static int q6elliptic_disable(struct q6elliptic *elliptic)
{
	int ret = 0;
	int cleanup_ret;

	if (elliptic->external_event_sent) {
		cleanup_ret = q6elliptic_set_config(elliptic,
						    ELLIPTIC_CONFIG_EXTERNAL_EVENT, 0);
		if (!cleanup_ret)
			elliptic->external_event_sent = false;
		else
			ret = cleanup_ret;
	}
	if (elliptic->engine_enabled) {
		cleanup_ret = q6elliptic_set_engine(elliptic, false);
		if (!cleanup_ret)
			elliptic->engine_enabled = false;
		else
			ret = cleanup_ret;
	}
	if (elliptic->pseudo_rx_started) {
		cleanup_ret = q6afe_pseudo_port_stop(elliptic->afe_port,
						     ELLIPTIC_PSEUDO_RX);
		if (!cleanup_ret)
			elliptic->pseudo_rx_started = false;
		else if (!ret)
			ret = cleanup_ret;
	}

	if (!elliptic->external_event_sent && !elliptic->engine_enabled &&
	    !elliptic->pseudo_rx_started) {
		elliptic->enabled = false;
		WRITE_ONCE(elliptic->state, -1);
	}
	return ret;
}

static ssize_t enable_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct q6elliptic *elliptic = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(elliptic->enabled));
}

static ssize_t enable_store(struct device *dev, struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct q6elliptic *elliptic = dev_get_drvdata(dev);
	bool enable;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;

	mutex_lock(&elliptic->lock);
	if (enable && elliptic->enabled) {
		ret = 0;
	} else if (enable) {
		ret = q6elliptic_disable(elliptic);
		if (!ret)
			ret = q6elliptic_enable(elliptic);
	} else if (elliptic->enabled || elliptic->engine_enabled ||
		   elliptic->pseudo_rx_started) {
		ret = q6elliptic_disable(elliptic);
	} else {
		ret = 0;
	}
	mutex_unlock(&elliptic->lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(enable);

static ssize_t rx_port_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct q6elliptic *elliptic = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(elliptic->pseudo_rx_started));
}

static ssize_t rx_port_store(struct device *dev,
			     struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct q6elliptic *elliptic = dev_get_drvdata(dev);
	bool enable;
	int ret;

	ret = kstrtobool(buf, &enable);
	if (ret)
		return ret;

	mutex_lock(&elliptic->lock);
	if (enable == elliptic->pseudo_rx_started) {
		ret = 0;
	} else if (enable && !elliptic->enabled) {
		ret = -EINVAL;
	} else if (enable) {
		ret = q6afe_pseudo_port_start(elliptic->afe_port,
					      ELLIPTIC_PSEUDO_RX);
		if (!ret)
			elliptic->pseudo_rx_started = true;
	} else {
		ret = q6afe_pseudo_port_stop(elliptic->afe_port,
					     ELLIPTIC_PSEUDO_RX);
		if (!ret)
			elliptic->pseudo_rx_started = false;
	}
	mutex_unlock(&elliptic->lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(rx_port);

static ssize_t operation_mode_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct q6elliptic *elliptic = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(elliptic->operation_mode));
}

static ssize_t operation_mode_store(struct device *dev,
				    struct device_attribute *attr,
				    const char *buf, size_t count)
{
	struct q6elliptic *elliptic = dev_get_drvdata(dev);
	s32 mode;
	int ret;

	ret = kstrtos32(buf, 0, &mode);
	if (ret)
		return ret;
	if (mode != 693 && mode != ELLIPTIC_PROXIMITY_MODE)
		return -EINVAL;

	mutex_lock(&elliptic->lock);
	if (elliptic->enabled || elliptic->engine_enabled ||
	    elliptic->pseudo_rx_started)
		ret = -EBUSY;
	else
		elliptic->operation_mode = mode;
	mutex_unlock(&elliptic->lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(operation_mode);

static ssize_t microphone_index_show(struct device *dev,
				     struct device_attribute *attr, char *buf)
{
	struct q6elliptic *elliptic = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", READ_ONCE(elliptic->microphone_index));
}

/* Stock uses channel 0. This stays writable so the channel can be swept from
 * userspace without rebuilding, which is the point of the first test. */
static ssize_t microphone_index_store(struct device *dev,
				      struct device_attribute *attr,
				      const char *buf, size_t count)
{
	struct q6elliptic *elliptic = dev_get_drvdata(dev);
	s32 index;
	int ret;

	ret = kstrtos32(buf, 0, &index);
	if (ret)
		return ret;
	if (index < 0 || index > ELLIPTIC_MICROPHONE_INDEX_MAX)
		return -EINVAL;

	mutex_lock(&elliptic->lock);
	if (elliptic->enabled || elliptic->engine_enabled ||
	    elliptic->pseudo_rx_started)
		ret = -EBUSY;
	else
		elliptic->microphone_index = index;
	mutex_unlock(&elliptic->lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(microphone_index);

/* Whether anyone is currently reading the proximity channel. The engine only
 * speaks while the ultrasound audio path is up, and bringing that path up
 * means opening two hostless PCMs, which is userspace work. This is how the
 * service that does it knows to bother. */
static ssize_t demand_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct q6elliptic *elliptic = dev_get_drvdata(dev);
	unsigned long last = READ_ONCE(elliptic->last_read);
	bool wanted = last &&
		time_before(jiffies,
			    last + msecs_to_jiffies(ELLIPTIC_DEMAND_TIMEOUT_MS));

	return sysfs_emit(buf, "%d\n", wanted);
}
static DEVICE_ATTR_RO(demand);

static ssize_t state_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct q6elliptic *elliptic = dev_get_drvdata(dev);
	int state = READ_ONCE(elliptic->state);

	if (state < 0)
		return sysfs_emit(buf, "unknown\n");
	return sysfs_emit(buf, "%s\n", state ? "near" : "far");
}
static DEVICE_ATTR_RO(state);

static ssize_t event_stats_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct q6elliptic *elliptic = dev_get_drvdata(dev);
	unsigned long flags;
	u32 event_count;
	u32 last_param;
	u32 last_size;

	spin_lock_irqsave(&elliptic->event_stats_lock, flags);
	event_count = elliptic->event_count;
	last_param = elliptic->last_event_param;
	last_size = elliptic->last_event_size;
	spin_unlock_irqrestore(&elliptic->event_stats_lock, flags);

	return sysfs_emit(buf, "events=%u last_param=%u last_size=%u\n",
			  event_count, last_param, last_size);
}
static DEVICE_ATTR_RO(event_stats);

static ssize_t diagnostics_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct q6elliptic *elliptic = dev_get_drvdata(dev);
	u32 diagnostics[ELLIPTIC_DIAGNOSTICS_WORDS];
	unsigned long flags;
	u32 count;
	ssize_t length = 0;
	u32 i;

	spin_lock_irqsave(&elliptic->event_stats_lock, flags);
	count = elliptic->diagnostics_words;
	memcpy(diagnostics, elliptic->diagnostics,
	       count * sizeof(*diagnostics));
	spin_unlock_irqrestore(&elliptic->event_stats_lock, flags);

	for (i = 0; i < count; i++)
		length += sysfs_emit_at(buf, length, "%u%c", diagnostics[i],
					(i + 1) % 4 ? ' ' : '\n');
	return length;
}
static DEVICE_ATTR_RO(diagnostics);

static ssize_t diagnostics_request_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t count)
{
	struct q6elliptic *elliptic = dev_get_drvdata(dev);
	bool request;
	int ret;

	ret = kstrtobool(buf, &request);
	if (ret)
		return ret;
	if (!request)
		return count;

	mutex_lock(&elliptic->lock);
	if (!elliptic->enabled)
		ret = -EINVAL;
	else
		ret = q6elliptic_set_config(elliptic,
					    ELLIPTIC_TRIGGER_DIAGNOSTICS, 0);
	mutex_unlock(&elliptic->lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_WO(diagnostics_request);

static ssize_t ramp_down_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct q6elliptic *elliptic = dev_get_drvdata(dev);
	bool ramp_down;
	int ret;

	ret = kstrtobool(buf, &ramp_down);
	if (ret)
		return ret;
	if (!ramp_down)
		return count;

	mutex_lock(&elliptic->lock);
	if (!elliptic->enabled)
		ret = -EINVAL;
	else
		ret = q6elliptic_ramp_down(elliptic);
	mutex_unlock(&elliptic->lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_WO(ramp_down);

static struct attribute *q6elliptic_attrs[] = {
	&dev_attr_enable.attr,
	&dev_attr_rx_port.attr,
	&dev_attr_operation_mode.attr,
	&dev_attr_microphone_index.attr,
	&dev_attr_demand.attr,
	&dev_attr_state.attr,
	&dev_attr_event_stats.attr,
	&dev_attr_diagnostics.attr,
	&dev_attr_diagnostics_request.attr,
	&dev_attr_ramp_down.attr,
	NULL,
};
ATTRIBUTE_GROUPS(q6elliptic);

static int q6elliptic_probe(struct platform_device *pdev)
{
	struct q6elliptic *elliptic;
	int ret;

	elliptic = devm_kzalloc(&pdev->dev, sizeof(*elliptic), GFP_KERNEL);
	if (!elliptic)
		return -ENOMEM;

	elliptic->dev = &pdev->dev;
	elliptic->state = -1;
	elliptic->operation_mode = ELLIPTIC_PROXIMITY_MODE;
	elliptic->microphone_index = 0;
	mutex_init(&elliptic->lock);
	spin_lock_init(&elliptic->event_stats_lock);
	platform_set_drvdata(pdev, elliptic);

	elliptic->afe_port = q6afe_port_get_from_id(&pdev->dev, SLIMBUS_2_TX);
	if (IS_ERR(elliptic->afe_port))
		return dev_err_probe(&pdev->dev, PTR_ERR(elliptic->afe_port),
				     "failed to acquire SLIMBUS_2_TX\n");

	elliptic->input = devm_input_allocate_device(&pdev->dev);
	if (!elliptic->input) {
		ret = -ENOMEM;
		goto put_port;
	}
	elliptic->input->name = "Elliptic ultrasonic proximity";
	elliptic->input->id.bustype = BUS_HOST;
	input_set_capability(elliptic->input, EV_MSC, MSC_RAW);

	ret = input_register_device(elliptic->input);
	if (ret)
		goto put_port;

	/* The private area holds a pointer rather than the structure itself so
	 * that the existing devm allocation and its drvdata stay as they are. */
	elliptic->iio = devm_iio_device_alloc(&pdev->dev, sizeof(elliptic));
	if (!elliptic->iio) {
		ret = -ENOMEM;
		goto put_port;
	}
	*(struct q6elliptic **)iio_priv(elliptic->iio) = elliptic;
	elliptic->iio->name = "elliptic_proximity";
	elliptic->iio->info = &q6elliptic_iio_info;
	elliptic->iio->modes = INDIO_DIRECT_MODE;
	elliptic->iio->channels = q6elliptic_channels;
	elliptic->iio->num_channels = ARRAY_SIZE(q6elliptic_channels);

	ret = devm_iio_device_register(&pdev->dev, elliptic->iio);
	if (ret)
		goto put_port;

	ret = q6afe_port_set_event_handler(elliptic->afe_port,
					   ELLIPTIC_EVENT_OPCODE,
					   q6elliptic_event, elliptic);
	if (ret)
		goto put_port;

	return 0;

put_port:
	q6afe_port_put(elliptic->afe_port);
	return ret;
}

static void q6elliptic_remove(struct platform_device *pdev)
{
	struct q6elliptic *elliptic = platform_get_drvdata(pdev);

	mutex_lock(&elliptic->lock);
	if ((elliptic->enabled || elliptic->external_event_sent ||
	     elliptic->engine_enabled || elliptic->pseudo_rx_started) &&
	    q6elliptic_disable(elliptic))
		dev_err(&pdev->dev, "failed to disable the remote engine\n");
	mutex_unlock(&elliptic->lock);

	q6afe_port_clear_event_handler(elliptic->afe_port);
	q6afe_port_put(elliptic->afe_port);
}

static const struct of_device_id q6elliptic_of_match[] = {
	{ .compatible = "oneplus,hotdog-elliptic-ultrasound" },
	{ }
};
MODULE_DEVICE_TABLE(of, q6elliptic_of_match);

static struct platform_driver q6elliptic_driver = {
	.probe = q6elliptic_probe,
	.remove = q6elliptic_remove,
	.driver = {
		.name = "q6-elliptic-ultrasound",
		.of_match_table = q6elliptic_of_match,
		.dev_groups = q6elliptic_groups,
	},
};
module_platform_driver(q6elliptic_driver);

MODULE_DESCRIPTION("OnePlus Elliptic ultrasonic proximity transport");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE(ELLIPTIC_CALIBRATION_V2_FIRMWARE);
