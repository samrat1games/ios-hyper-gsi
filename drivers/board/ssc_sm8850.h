/*
 * ssc=N (popsicle): the phone's sensors, from the audio DSP's sensor hub -- Qualcomm's SEE ("Sensors Execution
 * Environment"), which runs in the DSP's sensor protection domain and offers QMI service 400 (SNS client) on QRTR
 * (seen on every boot since 2026-11-12: "a service: 400 (0x190), version 1, instance 0, at node 5 port 17").
 *
 * Included by sm8850_dsp.c (it uses that file's QRTR link: qrtr_out_packet(), qrtr_servers[], tell()); the link's
 * thread hands every datagram for our ports SSC_PORT_BASE.. to ssc_input(), this file's thread does the rest.
 *
 * The protocol (Qualcomm's own definitions: github.com/qualcomm/sensinghub, apis/proto/sns_*.proto and
 * core/qshQmiIDL/sns_client_api_v01.[ch], BSD-3-Clause-Clear; the layout first written down for iOS by the
 * Pixel 5 port ios-redfin's phone/sensors/sns.[ch], MIT):
 *   QMI 0x20 SNS_CLIENT_REQ: TLV 0x01 = u16 length + a protobuf sns_client_request_msg, TLV 0x10 use_jumbo_report (u8)
 *        answer: TLV 0x02 result (u16 result, u16 error), 0x10 client_id (u64), 0x11 result (u32)
 *   QMI 0x21 / 0x22 report / jumbo report (indications): TLV 0x01 client_id, TLV 0x02 = u16 length + sns_client_event_msg
 *   QMI 0x24 SNS_CLIENT_VERSION_REQ: no TLVs; answer TLV 0x10 = u16 length + sns_client_version_response_msg
 *   sns_client_request_msg { 1 suid {1 fixed64 low, 2 fixed64 high}; 2 fixed32 msg_id; 3 susp_config {1 proc (APSS 1),
 *                            2 delivery (WAKEUP 0)}; 4 sns_std_request {2 bytes payload} }
 *   sns_client_event_msg   { 1 suid; 2 repeated event {1 fixed32 msg_id, 2 fixed64 timestamp, 3 bytes payload} }
 *   the SUID lookup sensor abababab abababab / abababab abababab: 512 sns_suid_req {1 string data_type,
 *       2 bool register_updates, 3 bool default_only} -> 768 sns_suid_event {1 string data_type, 2 repeated suid}
 *   any sensor: 1 attribute request (no payload) -> 128 sns_std_attr_event {1 repeated attr {1 int32 id, 2 value
 *       {1 repeated data {1 subtype (a value), 2 string, 3 float, 4 sfixed64, 5 bool}}}}; 130 error {1 enum}; 10 disable
 *   streaming sensors: 513 sns_std_sensor_config {1 float sample_rate}; on-change ones: 514 (no payload);
 *       data: 1025 sns_std_sensor_event {1 repeated float, 2 status}; proximity 769 {1 near, 2 raw_adc, 3 status}
 *
 *   ssc=1  a look, reading only: the hub's version, the sensors it has for each data type (SUID lookups) and each
 *          one's attributes (name, vendor, hardware id, stream type, rates, range), all to the log as "ssc: ..."
 *   ssc=2  ... and then 30 s of samples from the motion, light and proximity sensors (the first few and a count),
 *          each stream switched off again at the end. Nothing is given to iOS yet.
 *
 * No floating point in the kernel: floats are taken and given as their IEEE-754 bits and logged in thousandths.
 */

#define SSC_SERVICE             400u
#define SSC_PORT_BASE           0x4100u         /* our QRTR ports: one per conversation */
#define SSC_PORTS               96u
#define SSC_QMI_REQ             0x20u
#define SSC_QMI_IND             0x21u
#define SSC_QMI_JUMBO_IND       0x22u
#define SSC_QMI_VERSION         0x24u

enum { SSC_PB_VARINT = 0, SSC_PB_FIXED64 = 1, SSC_PB_LEN = 2, SSC_PB_FIXED32 = 5 };

enum { SSC_MSG_ATTR_REQ = 1, SSC_MSG_DISABLE = 10, SSC_MSG_ATTR_EVENT = 128, SSC_MSG_ERROR_EVENT = 130,
       SSC_MSG_SUID_REQ = 512, SSC_MSG_SENSOR_CONFIG = 513, SSC_MSG_ONCHANGE_CONFIG = 514, SSC_MSG_SUID_EVENT = 768,
       SSC_MSG_PHYSICAL_CONFIG_EVENT = 768, SSC_MSG_PROXIMITY_EVENT = 769, SSC_MSG_SENSOR_EVENT = 1025 };

enum { SSC_ATTR_NAME = 0, SSC_ATTR_VENDOR = 1, SSC_ATTR_TYPE = 2, SSC_ATTR_AVAILABLE = 3, SSC_ATTR_RATES = 6,
       SSC_ATTR_RANGES = 11, SSC_ATTR_STREAM_TYPE = 16, SSC_ATTR_HW_ID = 18, SSC_ATTR_PHYSICAL_SENSOR = 21 };

static void ssc_input(uint32_t port, const uint8_t *data, uint32_t length);

/*
 * The loader's log keeps its beginning and its latest part; what comes between (the minute the DSP comes up in) is
 * written over by the GPU's lines before it can be fetched (2026-12-02, first ssc=2 boot: no "ssc:" line survived).
 * So every line said here is also kept, and the thread says them all again every 15 s for ten minutes at its end.
 */
#define SSC_KEPT                256u
static char ssc_kept[SSC_KEPT][208];
static unsigned ssc_kept_count;

static int ssc_say(const char *format, ...) __printflike(1, 2);

static int
ssc_say(const char *format, ...)
{
	char line[208];
	va_list list;
	int length;

	va_start(list, format);
	length = vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	if (ssc_kept_count < SSC_KEPT) {
		strlcpy(ssc_kept[ssc_kept_count++], line, sizeof(ssc_kept[0]));
	}
	tell("%s", line);
	return length;
}

static char ssc_none[400];      /* the data types the hub has no sensor of, said once */

/* (board/fastrpc_sm8850.h, included further down: with frpc=1 the look waits until the hub has had its files) */
static uint32_t frpc_level;
static volatile bool frpc_settled;

/* ---- what the link's thread hands over ---- */

struct ssc_msg {
	struct ssc_msg *next;
	uint32_t port, length;
	uint8_t data[];
};

static LCK_MTX_DECLARE(ssc_lock, &adsp_lock_group);
static struct ssc_msg *ssc_first, *ssc_last;
static volatile bool ssc_running;
static uint32_t ssc_queued, ssc_dropped, ssc_level;

static void
ssc_input(uint32_t port, const uint8_t *data, uint32_t length)
{
	struct ssc_msg *m;

	if (!ssc_running || length > 16384 || ssc_queued >= 128) {
		ssc_dropped++;
		return;
	}
	m = kalloc_data(sizeof(*m) + length, Z_WAITOK | Z_ZERO);
	if (m == NULL) {
		ssc_dropped++;
		return;
	}
	m->port = port;
	m->length = length;
	memcpy(m->data, data, length);
	lck_mtx_lock(&ssc_lock);
	if (ssc_last != NULL) {
		ssc_last->next = m;
	} else {
		ssc_first = m;
	}
	ssc_last = m;
	ssc_queued++;
	lck_mtx_unlock(&ssc_lock);
}

static struct ssc_msg *
ssc_pop(void)
{
	struct ssc_msg *m;

	lck_mtx_lock(&ssc_lock);
	if ((m = ssc_first) != NULL) {
		ssc_first = m->next;
		ssc_last = ssc_first == NULL ? NULL : ssc_last;
		ssc_queued--;
	}
	lck_mtx_unlock(&ssc_lock);
	return m;
}

/* ---- protobuf, the little of it needed ---- */

struct ssc_pb {
	uint8_t *b;
	uint32_t n, cap;
	bool err;
};

static void
ssc_pb_raw(struct ssc_pb *w, const void *p, uint32_t n)
{
	if (w->err || w->n + n > w->cap) {
		w->err = true;
		return;
	}
	memcpy(w->b + w->n, p, n);
	w->n += n;
}

static void
ssc_pb_varint_raw(struct ssc_pb *w, uint64_t v)
{
	uint8_t t[10];
	uint32_t n = 0;

	do {
		t[n] = (uint8_t)(v & 0x7f);
		v >>= 7;
		t[n] |= v != 0 ? 0x80 : 0;
		n++;
	} while (v != 0 && n < sizeof(t));
	ssc_pb_raw(w, t, n);
}

static void
ssc_pb_varint(struct ssc_pb *w, uint32_t field, uint64_t v)
{
	ssc_pb_varint_raw(w, (uint64_t)field << 3 | SSC_PB_VARINT);
	ssc_pb_varint_raw(w, v);
}

static void
ssc_pb_fixed32(struct ssc_pb *w, uint32_t field, uint32_t v)
{
	uint8_t t[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };

	ssc_pb_varint_raw(w, (uint64_t)field << 3 | SSC_PB_FIXED32);
	ssc_pb_raw(w, t, 4);
}

static void
ssc_pb_fixed64(struct ssc_pb *w, uint32_t field, uint64_t v)
{
	uint8_t t[8];

	for (unsigned i = 0; i < 8; i++) {
		t[i] = (uint8_t)(v >> (8 * i));
	}
	ssc_pb_varint_raw(w, (uint64_t)field << 3 | SSC_PB_FIXED64);
	ssc_pb_raw(w, t, 8);
}

static void
ssc_pb_bytes(struct ssc_pb *w, uint32_t field, const void *p, uint32_t n)
{
	ssc_pb_varint_raw(w, (uint64_t)field << 3 | SSC_PB_LEN);
	ssc_pb_varint_raw(w, n);
	ssc_pb_raw(w, p, n);
}

struct ssc_rd {
	const uint8_t *p, *end;
};

struct ssc_field {
	uint32_t num;
	uint8_t wt;
	uint64_t v;
	const uint8_t *data;
	uint32_t len;
};

static bool
ssc_rd_varint(struct ssc_rd *r, uint64_t *v)
{
	*v = 0;
	for (unsigned shift = 0; shift < 70 && r->p < r->end; shift += 7) {
		uint8_t b = *r->p++;

		*v |= (uint64_t)(b & 0x7f) << shift;
		if ((b & 0x80) == 0) {
			return true;
		}
	}
	return false;
}

/* 1: a field, 0: the end, -1: not well formed */
static int
ssc_next(struct ssc_rd *r, struct ssc_field *f)
{
	uint64_t key;

	if (r->p >= r->end) {
		return 0;
	}
	if (!ssc_rd_varint(r, &key)) {
		return -1;
	}
	f->num = (uint32_t)(key >> 3);
	f->wt = (uint8_t)(key & 7);
	f->v = 0;
	f->data = NULL;
	f->len = 0;
	switch (f->wt) {
	case SSC_PB_VARINT:
		return ssc_rd_varint(r, &f->v) ? 1 : -1;
	case SSC_PB_FIXED64:
		if (r->end - r->p < 8) {
			return -1;
		}
		for (unsigned i = 0; i < 8; i++) {
			f->v |= (uint64_t)r->p[i] << (8 * i);
		}
		r->p += 8;
		return 1;
	case SSC_PB_FIXED32:
		if (r->end - r->p < 4) {
			return -1;
		}
		f->v = (uint64_t)r->p[0] | (uint64_t)r->p[1] << 8 | (uint64_t)r->p[2] << 16 | (uint64_t)r->p[3] << 24;
		r->p += 4;
		return 1;
	case SSC_PB_LEN: {
		uint64_t n;

		if (!ssc_rd_varint(r, &n) || n > (uint64_t)(r->end - r->p)) {
			return -1;
		}
		f->data = r->p;
		f->len = (uint32_t)n;
		r->p += n;
		return 1;
	}
	default:
		return -1;
	}
}

static void
ssc_rd_init(struct ssc_rd *r, const uint8_t *p, uint32_t n)
{
	r->p = p;
	r->end = p + n;
}

/* an IEEE-754 single (its bits) in thousandths, without the FPU */
static int64_t
ssc_milli(uint32_t bits)
{
	int32_t exponent = (int32_t)((bits >> 23) & 0xff);
	uint64_t mantissa = bits & 0x7fffff, value;
	int32_t shift;

	if (exponent == 0xff) {
		return (bits >> 31) ? INT64_MIN : INT64_MAX;
	}
	if (exponent == 0) {
		return 0;               /* (subnormals: below a thousandth) */
	}
	mantissa |= 0x800000;
	shift = exponent - 150;         /* value = mantissa * 2^shift */
	if (shift >= 0) {
		value = shift > 28 ? (uint64_t)INT64_MAX : (mantissa * 1000) << shift;
	} else {
		value = -shift > 60 ? 0 : (mantissa * 1000) >> -shift;
	}
	return (bits >> 31) ? -(int64_t)value : (int64_t)value;
}

/* floats of a field: one fixed32, or packed */
static unsigned
ssc_floats(const struct ssc_field *f, int64_t *out, unsigned count, unsigned max)
{
	if (f->wt == SSC_PB_FIXED32) {
		if (count < max) {
			out[count++] = ssc_milli((uint32_t)f->v);
		}
	} else if (f->wt == SSC_PB_LEN) {
		for (uint32_t at = 0; at + 4 <= f->len && count < max; at += 4) {
			out[count++] = ssc_milli((uint32_t)f->data[at] | (uint32_t)f->data[at + 1] << 8 |
			    (uint32_t)f->data[at + 2] << 16 | (uint32_t)f->data[at + 3] << 24);
		}
	}
	return count;
}

/* ---- the conversations ---- */

enum { SSC_ROLE_NONE, SSC_ROLE_LOOKUP, SSC_ROLE_ATTR, SSC_ROLE_DATA };

struct ssc_sensor {
	char type[24], name[40], vendor[32];
	uint64_t low, high;
	int64_t hw_id, rate_min, rate_max, range_min, range_max;
	int32_t stream_type;
	bool physical, available, have_attrs;
};

struct ssc_stream {
	uint8_t role;
	char type[24];
	unsigned sensor;                /* SSC_ROLE_ATTR / _DATA: its ssc_found[] */
	volatile bool done;
	bool answered, refused, told_config;
	uint32_t events, samples, last_status;
	int64_t last[6];
	unsigned last_count;
};

static struct ssc_stream ssc_streams[SSC_PORTS];
static struct ssc_sensor ssc_found[40];
static unsigned ssc_found_count;
static uint32_t ssc_node, ssc_port;
static uint16_t ssc_transaction = 1;

static const uint64_t ssc_lookup_suid = 0xababababababababull;

static void ssc_publish(struct ssc_stream *st, uint32_t msg_id, const int64_t *v, unsigned count, uint32_t status);

/* ---- ssc=3 state (what the samples become for iOS: ssc_publish() and the sysctls below it) ---- */
static int32_t ssc_rate[3];
static uint64_t ssc_rate_at;                    /* mach_absolute_time of the latest gyroscope sample (0: none good yet) */
static volatile int32_t ssc_lux_mlx = -1, ssc_proximity = -1, ssc_pressure_pa = -1, ssc_temp_mc = -100000;
static int32_t ssc_mag[4];                      /* x y z (thousandths of uT), status */
static int32_t ssc_mag_raw[3];                  /* (12-09) the same, before the hub's bias: libhakios-motion's own calibration */
/*
 * (12-03) the compass's bias from the hub's "mag_cal" (Xiaomi/AKM "Calibrated Mag"): sns_cal_event (msg 1022) {1 repeated
 * float bias, 2 scale, 3 matrix, 4 status} -- the phone's own magnets (cameras, speakers) worked out as it moves; the
 * calibrated field = raw - bias. Taken once its status is 1 (low) or better; until then the raw field is given.
 */
static int32_t ssc_mag_bias[3], ssc_mag_bias_status = -1;
static uint32_t ssc_mag_bias_events;
static volatile uint32_t ssc_wakes;             /* hw.sensors.wake_gestures: the hub's raise-to-wake detections */
static volatile uint32_t ssc_lux_reads;         /* how often hw.sensors.lux was read (backboardd's hid_hub.h looks every 40 ms) */
extern uint32_t hakios_imu_sample_reads;        /* (imu.c) how often hw.sensors.sample was (hid_motion.h, hid_gyro.h) */
static int64_t ssc_light[6];                    /* the light sensor's last sample, all of it */
static unsigned ssc_light_count;
static uint32_t ssc_counts[8];                  /* samples of: accel gyro light prox mag pressure */
static LCK_SPIN_DECLARE(ssc_shown_lock, &adsp_lock_group);

static bool
ssc_qmi_send(unsigned index, uint16_t id, const uint8_t *pb, uint32_t n)
{
	uint8_t m[7 + 3 + 2 + 1000 + 4];
	uint32_t at = 7;
	int error;

	if (n > 1000) {
		return false;
	}
	if (id == SSC_QMI_REQ) {
		m[at++] = 0x01;
		m[at++] = (uint8_t)(n + 2);
		m[at++] = (uint8_t)((n + 2) >> 8);
		m[at++] = (uint8_t)n;
		m[at++] = (uint8_t)(n >> 8);
		memcpy(m + at, pb, n);
		at += n;
		m[at++] = 0x10;         /* use_jumbo_report: big attribute lists in one indication */
		m[at++] = 1;
		m[at++] = 0;
		m[at++] = 1;
	}
	m[0] = 0;
	m[1] = (uint8_t)ssc_transaction;
	m[2] = (uint8_t)(ssc_transaction >> 8);
	m[3] = (uint8_t)id;
	m[4] = (uint8_t)(id >> 8);
	m[5] = (uint8_t)(at - 7);
	m[6] = (uint8_t)((at - 7) >> 8);
	ssc_transaction = (uint16_t)(ssc_transaction + 1 == 0 ? 1 : ssc_transaction + 1);
	error = qrtr_out_packet(QRTR_DATA, SSC_PORT_BASE + index, ssc_node, ssc_port, m, at);
	if (error != 0) {
		ssc_say("ssc: port %u: not sent (%d)\n", index, error);
	}
	return error == 0;
}

static bool
ssc_request(unsigned index, uint64_t low, uint64_t high, uint32_t msg_id, const uint8_t *payload, uint32_t plen)
{
	uint8_t suid[24], susp[8], request[300], out[400];
	struct ssc_pb s = { suid, 0, sizeof(suid), false }, c = { susp, 0, sizeof(susp), false };
	struct ssc_pb q = { request, 0, sizeof(request), false }, w = { out, 0, sizeof(out), false };

	ssc_pb_fixed64(&s, 1, low);
	ssc_pb_fixed64(&s, 2, high);
	ssc_pb_varint(&c, 1, 1);        /* SNS_STD_CLIENT_PROCESSOR_APSS */
	ssc_pb_varint(&c, 2, 0);        /* SNS_CLIENT_DELIVERY_WAKEUP: never held back for a sleeping processor */
	if (plen != 0) {
		ssc_pb_bytes(&q, 2, payload, plen);
	}
	ssc_pb_bytes(&w, 1, suid, s.n);
	ssc_pb_fixed32(&w, 2, msg_id);
	ssc_pb_bytes(&w, 3, susp, c.n);
	ssc_pb_bytes(&w, 4, request, q.n);      /* (required, also when empty) */
	if (s.err || c.err || q.err || w.err) {
		return false;
	}
	return ssc_qmi_send(index, SSC_QMI_REQ, out, w.n);
}

/* the port is ours no more: QRTR's DEL_CLIENT, as Linux's qrtr sends when a socket closes */
static void
ssc_close(unsigned index)
{
	struct qrtr_control bye = { .command = QRTR_DEL_CLIENT, .words = { QRTR_US, SSC_PORT_BASE + index } };

	qrtr_out_packet(QRTR_DEL_CLIENT, SSC_PORT_BASE + index, ssc_node, QRTR_CONTROL, &bye, sizeof(bye));
	ssc_streams[index].role = SSC_ROLE_NONE;
}

static void
ssc_copy(char *to, uint32_t size, const struct ssc_field *f)
{
	uint32_t n = MIN(f->len, size - 1);

	for (uint32_t i = 0; i < n; i++) {
		to[i] = f->data[i] >= 0x20 && f->data[i] < 0x7f ? (char)f->data[i] : '?';
	}
	to[n] = 0;
}

static bool
ssc_suid(const uint8_t *p, uint32_t n, uint64_t *low, uint64_t *high)
{
	struct ssc_rd r;
	struct ssc_field f;
	unsigned got = 0;
	int rc;

	ssc_rd_init(&r, p, n);
	while ((rc = ssc_next(&r, &f)) == 1) {
		if (f.num == 1 && f.wt == SSC_PB_FIXED64) {
			*low = f.v;
			got |= 1;
		} else if (f.num == 2 && f.wt == SSC_PB_FIXED64) {
			*high = f.v;
			got |= 2;
		}
	}
	return rc == 0 && got == 3;
}

/* one sns_std_attr_value: its first string, integer and bool, and its floats (one level of subtypes down: ranges) */
struct ssc_value {
	char str[40];
	int64_t sint, flt[8];
	unsigned flts;
	bool has_str, has_sint, has_bool, boolean;
};

static void
ssc_value(const uint8_t *p, uint32_t n, struct ssc_value *v, unsigned depth)
{
	struct ssc_rd r, d;
	struct ssc_field f, g;

	ssc_rd_init(&r, p, n);
	while (ssc_next(&r, &f) == 1) {
		if (f.num != 1 || f.wt != SSC_PB_LEN) {
			continue;
		}
		ssc_rd_init(&d, f.data, f.len);
		while (ssc_next(&d, &g) == 1) {
			if (g.num == 1 && g.wt == SSC_PB_LEN && depth < 2) {
				ssc_value(g.data, g.len, v, depth + 1);
			} else if (g.num == 2 && g.wt == SSC_PB_LEN && !v->has_str) {
				ssc_copy(v->str, sizeof(v->str), &g);
				v->has_str = true;
			} else if (g.num == 3) {
				v->flts = ssc_floats(&g, v->flt, v->flts, 8);
			} else if (g.num == 4 && g.wt == SSC_PB_FIXED64 && !v->has_sint) {
				v->sint = (int64_t)g.v;         /* sfixed64 */
				v->has_sint = true;
			} else if (g.num == 5 && g.wt == SSC_PB_VARINT && !v->has_bool) {
				v->boolean = g.v != 0;
				v->has_bool = true;
			}
		}
	}
}

static void
ssc_attributes(struct ssc_sensor *s, const uint8_t *p, uint32_t n)
{
	struct ssc_rd r, a;
	struct ssc_field f, g;

	ssc_rd_init(&r, p, n);
	s->hw_id = -1;
	s->stream_type = -1;
	while (ssc_next(&r, &f) == 1) {
		int64_t id = -1;
		struct ssc_value v;

		if (f.num != 1 || f.wt != SSC_PB_LEN) {
			continue;
		}
		bzero(&v, sizeof(v));
		ssc_rd_init(&a, f.data, f.len);
		while (ssc_next(&a, &g) == 1) {
			if (g.num == 1 && g.wt == SSC_PB_VARINT) {
				id = (int32_t)g.v;
			} else if (g.num == 2 && g.wt == SSC_PB_LEN) {
				ssc_value(g.data, g.len, &v, 0);
			}
		}
		switch (id) {
		case SSC_ATTR_NAME:
			if (v.has_str) {
				strlcpy(s->name, v.str, sizeof(s->name));
			}
			break;
		case SSC_ATTR_VENDOR:
			if (v.has_str) {
				strlcpy(s->vendor, v.str, sizeof(s->vendor));
			}
			break;
		case SSC_ATTR_AVAILABLE:
			s->available = v.has_bool && v.boolean;
			break;
		case SSC_ATTR_RATES:
			for (unsigned i = 0; i < v.flts; i++) {
				s->rate_min = i == 0 || v.flt[i] < s->rate_min ? v.flt[i] : s->rate_min;
				s->rate_max = i == 0 || v.flt[i] > s->rate_max ? v.flt[i] : s->rate_max;
			}
			break;
		case SSC_ATTR_RANGES:
			if (v.flts >= 2) {
				s->range_min = v.flt[0];
				s->range_max = v.flt[1];
			}
			break;
		case SSC_ATTR_STREAM_TYPE:
			s->stream_type = v.has_sint ? (int32_t)v.sint : -1;
			break;
		case SSC_ATTR_HW_ID:
			s->hw_id = v.has_sint ? v.sint : -1;
			break;
		case SSC_ATTR_PHYSICAL_SENSOR:
			s->physical = v.has_bool && v.boolean;
			break;
		}
	}
	s->have_attrs = true;
}

static void
ssc_event(unsigned index, uint64_t low, uint64_t high, uint32_t msg_id, const uint8_t *p, uint32_t n)
{
	struct ssc_stream *st = &ssc_streams[index];
	struct ssc_rd r;
	struct ssc_field f;

	st->events++;
	if (msg_id == SSC_MSG_ERROR_EVENT) {
		uint64_t error = 0xff;

		ssc_rd_init(&r, p, n);
		while (ssc_next(&r, &f) == 1) {
			error = f.num == 1 && f.wt == SSC_PB_VARINT ? f.v : error;
		}
		ssc_say("ssc: port %u (%s): ERROR EVENT %llu\n", index, st->type, error);
		st->done = st->role != SSC_ROLE_DATA;
		return;
	}
	switch (st->role) {
	case SSC_ROLE_LOOKUP:
		if (msg_id == SSC_MSG_SUID_EVENT) {
			char type[24] = "";
			unsigned found = 0;

			ssc_rd_init(&r, p, n);
			while (ssc_next(&r, &f) == 1) {
				uint64_t sl = 0, sh = 0;

				if (f.num == 1 && f.wt == SSC_PB_LEN) {
					ssc_copy(type, sizeof(type), &f);
				} else if (f.num == 2 && f.wt == SSC_PB_LEN && ssc_suid(f.data, f.len, &sl, &sh)) {
					found++;
					if (ssc_found_count < sizeof(ssc_found) / sizeof(ssc_found[0])) {
						struct ssc_sensor *s = &ssc_found[ssc_found_count++];

						bzero(s, sizeof(*s));
						strlcpy(s->type, st->type, sizeof(s->type));
						s->low = sl;
						s->high = sh;
					}
				}
			}
			if (found == 0) {
				strlcat(ssc_none, " ", sizeof(ssc_none));
				strlcat(ssc_none, st->type, sizeof(ssc_none));
			} else {
				ssc_say("ssc: \"%s\": %u sensor%s\n", type[0] ? type : st->type, found, found == 1 ? "" : "s");
			}
			st->done = true;
		}
		break;
	case SSC_ROLE_ATTR:
		if (msg_id == SSC_MSG_ATTR_EVENT && st->sensor < ssc_found_count) {
			ssc_attributes(&ssc_found[st->sensor], p, n);
			st->done = true;
		}
		break;
	case SSC_ROLE_DATA:
		if (msg_id == SSC_MSG_SENSOR_EVENT || msg_id == SSC_MSG_PROXIMITY_EVENT) {
			int64_t values[6];
			unsigned count = 0;
			uint32_t status = 0;
			char line[160] = "";

			ssc_rd_init(&r, p, n);
			while (ssc_next(&r, &f) == 1) {
				if (msg_id == SSC_MSG_SENSOR_EVENT && f.num == 1) {
					count = ssc_floats(&f, values, count, 6);
				} else if (msg_id == SSC_MSG_SENSOR_EVENT && f.num == 2 && f.wt == SSC_PB_VARINT) {
					status = (uint32_t)f.v;
				} else if (msg_id == SSC_MSG_PROXIMITY_EVENT && f.wt == SSC_PB_VARINT && count < 3) {
					values[count++] = (int64_t)f.v * 1000;  /* near/far, raw ADC, status: whole numbers */
				}
			}
			st->samples++;
			st->last_count = count;
			st->last_status = status;
			memcpy(st->last, values, sizeof(values));
			if (ssc_level >= 3) {
				ssc_publish(st, msg_id, values, count, status);
			}
			/* (ssc=3: the first three of each, and the light's first 30 -- what its numbers mean is still being learnt) */
			if (ssc_level >= 3 ? st->samples <= 3 || (strcmp(st->type, "ambient_light") == 0 && st->samples <= 30) :
			    st->samples <= 4 || st->samples % 50 == 0) {
				for (unsigned i = 0; i < count; i++) {
					snprintf(line + strlen(line), sizeof(line) - strlen(line), " %lld", (long long)values[i]);
				}
				ssc_say("ssc: %s #%u (msg %u, status %u): thousandths%s\n", st->type, st->samples, msg_id, status, line);
			}
		} else if (strcmp(st->type, "mag_cal") == 0 && msg_id == 1022) {
			/* sns_cal_event: the bias (field 1, floats) and its quality (field 4) */
			struct ssc_rd r2;
			struct ssc_field f2;
			int64_t bias[3] = { 0, 0, 0 };
			unsigned nb = 0;
			int32_t quality = 0;

			ssc_rd_init(&r2, p, n);
			while (ssc_next(&r2, &f2) == 1) {
				if (f2.num == 1) {
					nb = ssc_floats(&f2, bias, nb, 3);
				} else if (f2.num == 4 && f2.wt == SSC_PB_VARINT) {
					quality = (int32_t)f2.v;
				}
			}
			if (nb == 3) {
				lck_spin_lock(&ssc_shown_lock);
				for (unsigned i = 0; i < 3; i++) {
					ssc_mag_bias[i] = (int32_t)bias[i];
				}
				ssc_mag_bias_status = quality;
				lck_spin_unlock(&ssc_shown_lock);
			}
			if (ssc_mag_bias_events++ < 20) {
				ssc_say("ssc: compass bias %lld %lld %lld thousandths of uT, quality %d\n", (long long)bias[0], (long long)bias[1],
				    (long long)bias[2], quality);
			}
		} else if (strcmp(st->type, "mag_cal") == 0 && st->events <= 12) {
			/* (what the calibration says, raw: field by field, the first dozen events) */
			struct ssc_rd r2;
			struct ssc_field f2;
			char line[180] = "";

			ssc_rd_init(&r2, p, n);
			while (ssc_next(&r2, &f2) == 1 && strlen(line) < sizeof(line) - 24) {
				snprintf(line + strlen(line), sizeof(line) - strlen(line), " f%u/w%u=%lld", f2.num, f2.wt,
				    f2.wt == SSC_PB_FIXED32 ? (long long)ssc_milli((uint32_t)f2.v) : f2.wt == SSC_PB_LEN ? (long long)f2.len :
				    (long long)f2.v);
			}
			ssc_say("ssc: mag_cal message %u (%u bytes):%s\n", msg_id, n, line);
		} else if (strncmp(st->type, "tilt", 4) == 0 && msg_id != SSC_MSG_PHYSICAL_CONFIG_EVENT && msg_id != SSC_MSG_ATTR_EVENT &&
		    msg_id != 129 && ssc_level >= 3) {
			ssc_publish(st, msg_id, NULL, 0, 0);    /* (a wake detector's event, whatever its message: one detection) */
		} else if (msg_id == SSC_MSG_PHYSICAL_CONFIG_EVENT && !st->told_config) {
			int64_t rate = 0;

			st->told_config = true;
			ssc_rd_init(&r, p, n);
			while (ssc_next(&r, &f) == 1) {
				if (f.num == 1 && f.wt == SSC_PB_FIXED32) {
					rate = ssc_milli((uint32_t)f.v);
				}
			}
			ssc_say("ssc: %s: the sensor runs at %lld.%03lld Hz\n", st->type, (long long)(rate / 1000), (long long)(rate % 1000));
		}
		break;
	}
	(void)low;
	(void)high;
}

/*
 * ---- ssc=3: the hub's sensors for iOS (2026-12-02) ----
 *
 * The streams stay on, and each sample goes where iOS reads it:
 *   accel (m/s2, Android's axes: +g up when face up)   -> milli-g on Darwin's axes (all three negated: face up is
 *                                                         z = -1 g), hakios_imu_external_sample(): hw.sensors.sample /
 *                                                         .orientation -> backboardd's orientation, accelerometer services
 *   gyro (rad/s, the same axes and sense on both)      -> milli-rad/s, carried by the next accel sample (hid_gyro.h)
 *   ambient_light (data[0] lux, data[1] raw)           -> hakios_als_report() (backlight.c's automatic curve),
 *                                                         hw.sensors.lux (thousandths of a lux), hw.sensors.light (all)
 *   proximity (769: near/far, raw)                     -> hw.sensors.proximity: 1 near, 0 far, -1 not known
 *   mag (uT), pressure (hPa, then deg C)               -> hw.sensors.mag "x y z status" (thousandths of uT),
 *                                                         hw.sensors.pressure (Pa), hw.sensors.temp (thousandths of C)
 * One line per sensor for its first samples, then a summary every 5 minutes.
 */
extern void hakios_imu_external_sample(const int32_t mg[3], const int32_t rate[3], bool rated);
extern void hakios_als_report(uint32_t millilux, const char *source);
/* (the ssc=3 state is declared above ssc_event(), which uses it: "ssc=3 state") */

SYSCTL_DECL(_hw_sensors);

static int
ssc_sysctl_lux SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	int32_t value = ssc_lux_mlx;

	ssc_lux_reads++;
	return SYSCTL_OUT(req, &value, sizeof(value));
}

SYSCTL_PROC(_hw_sensors, OID_AUTO, lux, CTLTYPE_INT | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, ssc_sysctl_lux, "I",
    "the ambient light, thousandths of a lux (-1: not known yet): the sensor hub (ssc=3)");
SYSCTL_UINT(_hw_sensors, OID_AUTO, wake_gestures, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(uint32_t *, &ssc_wakes), 0,
    "how many raise-to-wake gestures the sensor hub has detected (ssc=3)");
SYSCTL_INT(_hw_sensors, OID_AUTO, proximity, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(int32_t *, &ssc_proximity), 0,
    "1 something near the screen, 0 far, -1 not known: the sensor hub (ssc=3)");
SYSCTL_INT(_hw_sensors, OID_AUTO, pressure, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(int32_t *, &ssc_pressure_pa), 0,
    "the air's pressure in pascals (-1: not known yet): the sensor hub (ssc=3)");
SYSCTL_INT(_hw_sensors, OID_AUTO, temp, CTLFLAG_RD | CTLFLAG_LOCKED, __DEVOLATILE(int32_t *, &ssc_temp_mc), 0,
    "the barometer's temperature, thousandths of a degree C: the sensor hub (ssc=3)");

static int
ssc_sysctl_mag SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char text[112];
	int32_t m[4], raw[3];

	lck_spin_lock(&ssc_shown_lock);
	memcpy(m, ssc_mag, sizeof(m));
	memcpy(raw, ssc_mag_raw, sizeof(raw));
	lck_spin_unlock(&ssc_shown_lock);
	snprintf(text, sizeof(text), "%d %d %d %d %d %d %d", m[0], m[1], m[2], m[3], raw[0], raw[1], raw[2]);
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}

static int
ssc_sysctl_light SYSCTL_HANDLER_ARGS
{
#pragma unused(oidp, arg1, arg2)
	char text[160] = "";
	int64_t l[6];
	unsigned n;

	lck_spin_lock(&ssc_shown_lock);
	memcpy(l, ssc_light, sizeof(l));
	n = ssc_light_count;
	lck_spin_unlock(&ssc_shown_lock);
	for (unsigned i = 0; i < n && i < 6; i++) {
		snprintf(text + strlen(text), sizeof(text) - strlen(text), i ? " %lld" : "%lld", (long long)l[i]);
	}
	return SYSCTL_OUT(req, text, strlen(text) + 1);
}

SYSCTL_PROC(_hw_sensors, OID_AUTO, mag, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, ssc_sysctl_mag, "A",
    "the magnetometer: x y z in thousandths of uT on Darwin's axes, its status (0 unreliable .. 3 high), then x y z raw (no hub bias)");
SYSCTL_PROC(_hw_sensors, OID_AUTO, light, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, NULL, 0, ssc_sysctl_light, "A",
    "the light sensor's last sample, all its numbers in thousandths (data[0] lux, data[1] raw ...)");

static const char *const ssc_count_names[] = { "accel", "gyro", "light", "proximity", "mag", "pressure" };

static void
ssc_publish(struct ssc_stream *st, uint32_t msg_id, const int64_t *v, unsigned count, uint32_t status)
{
	const char *t = st->type;
	unsigned which = 8;

	if (strcmp(t, "accel") == 0 && count >= 3) {
		int32_t mg[3];
		uint64_t now = mach_absolute_time(), ns = 0;

		for (unsigned i = 0; i < 3; i++) {
			mg[i] = (int32_t)(-v[i] * 1000 / 9807);         /* m/s2 (thousandths) -> milli-g, Android's +g up -> Darwin's -g */
		}
		absolutetime_to_nanoseconds(now - ssc_rate_at, &ns);
		hakios_imu_external_sample(mg, ssc_rate, ssc_rate_at != 0 && ns < 200000000ull);
		which = 0;
	} else if (strcmp(t, "gyro") == 0 && count >= 3) {
		if (status != 0) {      /* (its first samples are unreliable and wild: 34.9 rad/s, 12-02) */
			for (unsigned i = 0; i < 3; i++) {
				ssc_rate[i] = (int32_t)v[i];    /* thousandths of rad/s = milli-rad/s, the same axes */
			}
			ssc_rate_at = mach_absolute_time();
		}
		which = 1;
	} else if (strcmp(t, "ambient_light") == 0 && count >= 1) {
		lck_spin_lock(&ssc_shown_lock);
		for (unsigned i = 0; i < 6; i++) {
			ssc_light[i] = i < count ? v[i] : 0;
		}
		ssc_light_count = MIN(count, 6u);
		lck_spin_unlock(&ssc_shown_lock);
		if (v[0] >= 0 && v[0] < INT32_MAX) {
			ssc_lux_mlx = (int32_t)v[0];
			hakios_als_report((uint32_t)v[0], "tcs3760 (sensor hub)");
		}
		which = 2;
	} else if (strcmp(t, "proximity") == 0 && msg_id == SSC_MSG_PROXIMITY_EVENT && count >= 1) {
		ssc_proximity = v[0] != 0 ? 1 : 0;
		which = 3;
	} else if (strcmp(t, "mag") == 0 && count >= 3) {
		lck_spin_lock(&ssc_shown_lock);
		for (unsigned i = 0; i < 3; i++) {
			/* uT, the same axes and sense on both; less the hub's bias once it has one (above) */
			ssc_mag[i] = (int32_t)v[i] - (ssc_mag_bias_status >= 1 ? ssc_mag_bias[i] : 0);
			ssc_mag_raw[i] = (int32_t)v[i];
		}
		ssc_mag[3] = ssc_mag_bias_status >= 1 ? ssc_mag_bias_status : 0;
		lck_spin_unlock(&ssc_shown_lock);
		which = 4;
	} else if (strcmp(t, "pressure") == 0 && count >= 1) {
		ssc_pressure_pa = (int32_t)(v[0] / 10);         /* hPa (thousandths) -> Pa */
		if (count >= 3) {
			ssc_temp_mc = (int32_t)v[2];
		}
		which = 5;
	} else if (strncmp(t, "tilt", 4) == 0) {
		ssc_wakes++;
		ssc_say("ssc: raise to wake: the hub's %s fired (#%u, message %u)\n", t, ssc_wakes, msg_id);
	}
	if (which < 6) {
		ssc_counts[which]++;
	}
}

/* a field of a QMI message's TLVs */
static const uint8_t *
ssc_tlv(const uint8_t *fields, uint32_t length, uint8_t type, uint16_t *n)
{
	for (uint32_t at = 0; at + 3 <= length;) {
		uint16_t l = (uint16_t)(fields[at + 1] | fields[at + 2] << 8);

		if (at + 3u + l > length) {
			break;
		}
		if (fields[at] == type) {
			*n = l;
			return fields + at + 3;
		}
		at += 3u + l;
	}
	return NULL;
}

static void
ssc_handle(const struct ssc_msg *m)
{
	unsigned index = m->port - SSC_PORT_BASE;
	const uint8_t *d = m->data, *t;
	uint32_t length;
	uint16_t n = 0, id;

	if (m->length < 7 || index >= SSC_PORTS) {
		return;
	}
	id = (uint16_t)(d[3] | d[4] << 8);
	length = MIN((uint32_t)(d[5] | d[6] << 8), m->length - 7);
	if (d[0] == 2) {                /* an answer */
		ssc_streams[index].answered = true;
		if (id == SSC_QMI_VERSION) {
			uint32_t v[7] = { 0 };

			if ((t = ssc_tlv(d + 7, length, 0x10, &n)) != NULL && n >= 2) {
				struct ssc_rd r;
				struct ssc_field f;
				uint32_t pl = MIN((uint32_t)(t[0] | t[1] << 8), (uint32_t)n - 2);

				ssc_rd_init(&r, t + 2, pl);
				while (ssc_next(&r, &f) == 1) {
					if (f.num >= 1 && f.num <= 6 && f.wt == SSC_PB_VARINT) {
						v[f.num] = (uint32_t)f.v;
					}
				}
			}
			ssc_say("ssc: the hub's version: client %u.%u.%u, sensors %u.%u.%u%s\n", v[1], v[2], v[3], v[4], v[5], v[6],
			    t == NULL ? " (no version field in its answer)" : "");
			ssc_streams[index].done = true;
			return;
		}
		if ((t = ssc_tlv(d + 7, length, 0x02, &n)) != NULL && n >= 4) {
			uint16_t result = (uint16_t)(t[0] | t[1] << 8), error = (uint16_t)(t[2] | t[3] << 8);

			if (result != 0) {
				ssc_streams[index].refused = true;
				ssc_streams[index].done = true;
				ssc_say("ssc: port %u (%s): the request was REFUSED: result %u, error %u\n", index, ssc_streams[index].type,
				    result, error);
			}
		}
		return;
	}
	if (d[0] == 4 && (id == SSC_QMI_IND || id == SSC_QMI_JUMBO_IND) && (t = ssc_tlv(d + 7, length, 0x02, &n)) != NULL &&
	    n >= 2) {
		uint32_t pl = MIN((uint32_t)(t[0] | t[1] << 8), (uint32_t)n - 2);
		struct ssc_rd r, e;
		struct ssc_field f, g;
		uint64_t low = 0, high = 0;

		ssc_rd_init(&r, t + 2, pl);
		while (ssc_next(&r, &f) == 1) {
			if (f.num == 1 && f.wt == SSC_PB_LEN) {
				ssc_suid(f.data, f.len, &low, &high);
			} else if (f.num == 2 && f.wt == SSC_PB_LEN) {
				uint32_t msg_id = 0;
				const uint8_t *payload = (const uint8_t *)"";
				uint32_t plen = 0;

				ssc_rd_init(&e, f.data, f.len);
				while (ssc_next(&e, &g) == 1) {
					if (g.num == 1 && g.wt == SSC_PB_FIXED32) {
						msg_id = (uint32_t)g.v;
					} else if (g.num == 3 && g.wt == SSC_PB_LEN) {
						payload = g.data;
						plen = g.len;
					}
				}
				ssc_event(index, low, high, msg_id, payload, plen);
			}
		}
	}
}

/* what has come, handled, until *done or the time is up */
static void
ssc_pump(uint32_t ms, volatile bool *done)
{
	uint64_t end = now_us() + (uint64_t)ms * 1000;

	while (now_us() < end && (done == NULL || !*done)) {
		struct ssc_msg *m = ssc_pop();

		if (m == NULL) {
			sleep_ms(2);
			continue;
		}
		ssc_handle(m);
		kfree_data(m, sizeof(*m) + m->length);
	}
}

static const char *const ssc_types[] = {
	"accel", "gyro", "mag", "pressure", "ambient_light", "proximity", "rgb", "ambient_temperature", "humidity",
	"hall", "sar", "device_orient", "gravity", "rotv", "game_rv", "geomag_rv", "sig_motion", "amd", "pedometer",
	"tilt", "accel_cal", "gyro_cal", "mag_cal", "sensor_temperature", "registry", "resampler", "device_mode",
	"hinge_angle", "color", "presence", "human_presence_detect", "ontable_detect", "tilt_to_wake",
};

static void
ssc_look(void)
{
	unsigned ports = 0;

	for (unsigned i = 0; i < sizeof(ssc_types) / sizeof(ssc_types[0]) && ports < 40; i++, ports++) {
		uint8_t req[40];
		struct ssc_pb w = { req, 0, sizeof(req), false };
		struct ssc_stream *st = &ssc_streams[ports];

		bzero(st, sizeof(*st));
		st->role = SSC_ROLE_LOOKUP;
		strlcpy(st->type, ssc_types[i], sizeof(st->type));
		ssc_pb_bytes(&w, 1, ssc_types[i], (uint32_t)strlen(ssc_types[i]));
		ssc_pb_varint(&w, 2, 0);        /* register_updates: no */
		ssc_pb_varint(&w, 3, 0);        /* default_only: no, all of them */
		if (!ssc_request(ports, ssc_lookup_suid, ssc_lookup_suid, SSC_MSG_SUID_REQ, req, w.n)) {
			continue;
		}
		ssc_pump(1500, &st->done);
		if (!st->done) {
			ssc_say("ssc: \"%s\": no answer in 1.5 s%s\n", st->type, st->answered ? " (the request was taken)" : "");
		}
		ssc_request(ports, ssc_lookup_suid, ssc_lookup_suid, SSC_MSG_DISABLE, NULL, 0);
		ssc_pump(50, NULL);
		ssc_close(ports);
	}
	for (unsigned j = 0; j < ssc_found_count && 40 + j < SSC_PORTS; j++) {
		struct ssc_sensor *s = &ssc_found[j];
		struct ssc_stream *st = &ssc_streams[40 + j];

		bzero(st, sizeof(*st));
		st->role = SSC_ROLE_ATTR;
		st->sensor = j;
		strlcpy(st->type, s->type, sizeof(st->type));
		if (ssc_request(40 + j, s->low, s->high, SSC_MSG_ATTR_REQ, NULL, 0)) {
			ssc_pump(1500, &st->done);
		}
		if (s->have_attrs) {
			ssc_say("ssc: [%u] %s: \"%s\" (%s), hw %lld, physical %d, available %d, stream %d, rates %lld..%lld mHz, range "
			    "%lld..%lld thousandths, suid %016llx%016llx\n", j, s->type, s->name, s->vendor, (long long)s->hw_id,
			    s->physical, s->available, s->stream_type, (long long)s->rate_min, (long long)s->rate_max,
			    (long long)s->range_min, (long long)s->range_max, (unsigned long long)s->high, (unsigned long long)s->low);
		} else {
			ssc_say("ssc: [%u] %s: no attributes in 1.5 s (suid %016llx%016llx)\n", j, s->type, (unsigned long long)s->high,
			    (unsigned long long)s->low);
		}
		ssc_close(40 + j);
	}
}

/* ssc=2: 30 s of samples from the first sensor of each of these types */
static void
ssc_stream_test(void)
{
	static const struct {
		const char *type;
		uint32_t rate_bits;     /* the float asked for when it streams */
	} wanted[] = {
		{ "accel", 0x41200000u /* 10.0 */ }, { "gyro", 0x41200000u }, { "mag", 0x41200000u },
		{ "pressure", 0x40a00000u /* 5.0 */ }, { "ambient_light", 0x40a00000u }, { "proximity", 0x40a00000u },
		{ "tilt_to_wake", 0 }, { "tilt", 0 }, { "mag_cal", 0 },
	}, service[] = {        /* ssc=3: what iOS is given -- motion at 50 a second, the compass at 25 */
		{ "accel", 0x42480000u /* 50.0 */ }, { "gyro", 0x42480000u }, { "mag", 0x41c80000u /* 25.0 */ },
		{ "pressure", 0x40a00000u }, { "ambient_light", 0x40a00000u }, { "proximity", 0x40a00000u },
		/* raise to wake: the hub's own detector (sns_tilt_to_wake.json), else its plain tilt detector */
		{ "tilt_to_wake", 0 }, { "tilt", 0 },
		/* the compass's calibration (Xiaomi/AKM "Calibrated Mag"): what its events say is still being learnt (12-02) */
		{ "mag_cal", 0 },
	};
	unsigned started[12], count = 0;
	bool have_ttw = false;

	for (unsigned j = 0; j < ssc_found_count; j++) {
		have_ttw |= strcmp(ssc_found[j].type, "tilt_to_wake") == 0;
	}
	for (unsigned w = 0; w < sizeof(wanted) / sizeof(wanted[0]); w++) {
		if ((strncmp(wanted[w].type, "tilt", 4) == 0 || strcmp(wanted[w].type, "mag_cal") == 0) &&
		    (ssc_level < 3 || (have_ttw && strcmp(wanted[w].type, "tilt") == 0))) {
			continue;       /* (the wake detectors and the compass's calibration: ssc=3 only; the plain tilt only without tilt_to_wake) */
		}
		for (unsigned j = 0; j < ssc_found_count; j++) {
			struct ssc_sensor *s = &ssc_found[j];
			unsigned index = 80 + count;
			uint8_t config[8];
			struct ssc_pb c = { config, 0, sizeof(config), false };
			bool on_change = s->stream_type == 1;

			if (strcmp(s->type, wanted[w].type) != 0 || (s->have_attrs && !s->available)) {
				continue;
			}
			bzero(&ssc_streams[index], sizeof(ssc_streams[index]));
			ssc_streams[index].role = SSC_ROLE_DATA;
			ssc_streams[index].sensor = j;
			strlcpy(ssc_streams[index].type, s->type, sizeof(ssc_streams[index].type));
			if (!on_change) {
				ssc_pb_fixed32(&c, 1, ssc_level >= 3 ? service[w].rate_bits : wanted[w].rate_bits);
			}
			if (ssc_request(index, s->low, s->high, on_change ? SSC_MSG_ONCHANGE_CONFIG : SSC_MSG_SENSOR_CONFIG, config,
			    c.n)) {
				ssc_say("ssc: %s (\"%s\"): asked for its samples (%s)\n", s->type, s->name, on_change ? "on change" : "streaming");
				started[count++] = index;
			}
			break;
		}
	}
	if (ssc_level >= 3) {
		/* ssc=3: the streams stay on for good; the kept lines said again for ten minutes, then a summary every 5 min */
		ssc_say("ssc: %u streams on for iOS (ssc=3)\n", count);
		for (unsigned round = 1;; round++) {
			ssc_pump(15000, NULL);
			if (round <= 40) {
				tell("ssc: AGAIN %u/40 (%u lines):\n", round, ssc_kept_count);
				for (unsigned i = 0; i < ssc_kept_count; i++) {
					tell("%s", ssc_kept[i]);
				}
			}
			if (round % 20 == 0 || round == 2) {
				char line[200] = "";

				for (unsigned i = 0; i < 6; i++) {
					snprintf(line + strlen(line), sizeof(line) - strlen(line), " %s %u", ssc_count_names[i], ssc_counts[i]);
				}
				tell("ssc: %u s:%s; lux %d.%03d, proximity %d, %d Pa, mag %d %d %d (%d), wakes %u, %u dropped; read by iOS: "
				    "sample %u, lux %u\n", round * 15, line, ssc_lux_mlx / 1000, ssc_lux_mlx % 1000 < 0 ? 0 : ssc_lux_mlx % 1000,
				    ssc_proximity, ssc_pressure_pa, ssc_mag[0], ssc_mag[1], ssc_mag[2], ssc_mag[3], ssc_wakes, ssc_dropped,
				    hakios_imu_sample_reads, ssc_lux_reads);
			}
		}
	}
	ssc_pump(30000, NULL);
	for (unsigned i = 0; i < count; i++) {
		struct ssc_stream *st = &ssc_streams[started[i]];
		char line[120] = "";

		for (unsigned k = 0; k < st->last_count; k++) {
			snprintf(line + strlen(line), sizeof(line) - strlen(line), " %lld", (long long)st->last[k]);
		}
		ssc_say("ssc: %s: %u samples in 30 s (%u events)%s; the last, thousandths:%s\n", st->type, st->samples, st->events,
		    st->refused ? ", REFUSED" : "", line);
		ssc_request(started[i], ssc_found[st->sensor].low, ssc_found[st->sensor].high, SSC_MSG_DISABLE, NULL, 0);
	}
	ssc_pump(200, NULL);
	for (unsigned i = 0; i < count; i++) {
		ssc_close(started[i]);
	}
}

static void
ssc_thread(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t began = now_us();

	if (frpc_level != 0) {
		for (unsigned waited = 0; waited < 180 && !frpc_settled; waited++) {
			sleep_ms(1000);
		}
		ssc_say("ssc: the FastRPC file service %s; the look begins\n", frpc_settled ? "is done" : "is NOT done after 3 min");
		began = now_us();
	}
	for (unsigned waited = 0; waited < 30000 && ssc_node == 0; waited += 100) {
		for (unsigned i = 0; i < sizeof(qrtr_servers) / sizeof(qrtr_servers[0]); i++) {
			if (qrtr_servers[i].there && qrtr_servers[i].service == SSC_SERVICE) {
				ssc_node = qrtr_servers[i].node;
				ssc_port = qrtr_servers[i].port;
			}
		}
		if (ssc_node == 0) {
			sleep_ms(100);
		}
	}
	if (ssc_node == 0) {
		ssc_say("ssc: the DSP has told of no sensor service (QMI 400) in 30 s: nothing done\n");
		goto again;
	}
	ssc_say("ssc: ssc=%u: the sensor hub at node %u port %u\n", ssc_level, ssc_node, ssc_port);
	bzero(&ssc_streams[95], sizeof(ssc_streams[95]));
	strlcpy(ssc_streams[95].type, "version", sizeof(ssc_streams[95].type));
	if (ssc_qmi_send(95, SSC_QMI_VERSION, NULL, 0)) {
		ssc_pump(1500, &ssc_streams[95].done);
		if (!ssc_streams[95].done) {
			ssc_say("ssc: no answer to the version question in 1.5 s\n");
		}
	}
	ssc_close(95);
	ssc_look();
	ssc_say("ssc: no sensor of:%s\n", ssc_none[0] ? ssc_none : " (none missing)");
	ssc_say("ssc: %u sensors found in %llu ms; %u datagrams dropped\n", ssc_found_count, (now_us() - began) / 1000, ssc_dropped);
	if (ssc_level >= 2 && ssc_found_count != 0) {
		ssc_stream_test();
	}
	ssc_say("ssc: done (%llu ms, %u dropped)\n", (now_us() - began) / 1000, ssc_dropped);
again:
	ssc_running = false;
	for (struct ssc_msg *m; (m = ssc_pop()) != NULL;) {
		kfree_data(m, sizeof(*m) + m->length);
	}
	for (unsigned round = 1; round <= 40; round++) {
		sleep_ms(15000);
		tell("ssc: AGAIN %u/40 (%u lines):\n", round, ssc_kept_count);
		for (unsigned i = 0; i < ssc_kept_count; i++) {
			tell("%s", ssc_kept[i]);
		}
	}
	thread_terminate(current_thread());
}

static void
ssc_start(void)
{
	thread_t thread;

	if (!PE_parse_boot_argn("ssc", &ssc_level, sizeof(ssc_level)) || ssc_level == 0 || ssc_running) {
		return;
	}
	ssc_running = true;
	if (kernel_thread_start(ssc_thread, NULL, &thread) != KERN_SUCCESS) {
		ssc_running = false;
		ssc_say("ssc: no thread\n");
		return;
	}
	thread_deallocate(thread);
}
