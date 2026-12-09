// OBS Multistream - extra RTMP/RTMPS outputs that reuse OBS's main encoders.
// One encode, N uploads: no extra GPU/CPU cost, identical quality everywhere.
// Each output has its own socket + buffer, so a bad connection to one platform
// only drops frames on that platform.

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/platform.h>
#include <util/bmem.h>

#include <QWidget>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QCheckBox>
#include <QPushButton>
#include <QTimer>
#include <vector>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("obs-multistream", "en-US")

struct Row {
	const char *name;
	QCheckBox *enabled = nullptr;
	QLineEdit *server = nullptr;
	QLineEdit *key = nullptr;
	QLabel *stats = nullptr;
	QPushButton *toggle = nullptr;
	obs_service_t *svc = nullptr;
	obs_output_t *out = nullptr;
	uint64_t lastBytes = 0, lastNs = 0;
};

static char *cfg_path()
{
	return obs_module_config_path("targets.json");
}

class MultiStreamDock : public QWidget {
public:
	std::vector<Row *> rows;
	QTimer timer;

	MultiStreamDock() : QWidget(nullptr)
	{
		auto *lay = new QVBoxLayout(this);
		struct Def { const char *n; const char *s; };
		const Def defs[] = {
			{"YouTube", "rtmps://a.rtmps.youtube.com:443/live2"},
			{"Twitch", "rtmps://live.twitch.tv:443/app"},
			{"Facebook", "rtmps://live-api-s.facebook.com:443/rtmp/"},
			{"TikTok", ""}, // paste the per-session URL from TikTok LIVE Center
		};
		for (auto &d : defs) {
			auto *r = new Row();
			r->name = d.n;
			r->enabled = new QCheckBox(d.n);
			r->server = new QLineEdit(d.s);
			r->server->setPlaceholderText("Server URL");
			r->key = new QLineEdit();
			r->key->setPlaceholderText("Stream key");
			r->key->setEchoMode(QLineEdit::Password);
			r->stats = new QLabel("Idle");
			r->toggle = new QPushButton("Start");
			auto *top = new QHBoxLayout();
			top->addWidget(r->enabled, 1);
			top->addWidget(r->toggle);
			lay->addLayout(top);
			lay->addWidget(r->server);
			lay->addWidget(r->key);
			lay->addWidget(r->stats);
			rows.push_back(r);
			QObject::connect(r->toggle, &QPushButton::clicked, this, [this, r]() {
				if (r->out) stop(r);
				else start(r);
			});
		}
		lay->addStretch();
		load();
		QObject::connect(&timer, &QTimer::timeout, this, [this]() { tick(); });
		timer.start(1000);
	}

	void load()
	{
		char *p = cfg_path();
		obs_data_t *d = obs_data_create_from_json_file(p);
		bfree(p);
		if (!d) return;
		for (auto *r : rows) {
			obs_data_t *t = obs_data_get_obj(d, r->name);
			if (!t) continue;
			r->enabled->setChecked(obs_data_get_bool(t, "enabled"));
			const char *s = obs_data_get_string(t, "server");
			if (s && *s) r->server->setText(s);
			r->key->setText(obs_data_get_string(t, "key"));
			obs_data_release(t);
		}
		obs_data_release(d);
	}

	void save()
	{
		obs_data_t *d = obs_data_create();
		for (auto *r : rows) {
			obs_data_t *t = obs_data_create();
			obs_data_set_bool(t, "enabled", r->enabled->isChecked());
			obs_data_set_string(t, "server", r->server->text().toUtf8().constData());
			obs_data_set_string(t, "key", r->key->text().toUtf8().constData());
			obs_data_set_obj(d, r->name, t);
			obs_data_release(t);
		}
		char *dir = obs_module_config_path("");
		os_mkdirs(dir);
		bfree(dir);
		char *p = cfg_path();
		obs_data_save_json_safe(d, p, "tmp", "bak");
		bfree(p);
		obs_data_release(d);
	}

	void start(Row *r)
	{
		if (r->out) return;
		obs_output_t *main = obs_frontend_get_streaming_output();
		if (!main) {
			r->stats->setText("Start the main OBS stream first");
			return;
		}
		obs_encoder_t *v = obs_output_get_video_encoder(main);
		obs_encoder_t *a = obs_output_get_audio_encoder(main, 0);
		if (!v || !a) {
			r->stats->setText("Main output has no shared encoders (turn off Enhanced Broadcasting)");
			obs_output_release(main);
			return;
		}
		save();

		obs_data_t *ss = obs_data_create();
		obs_data_set_string(ss, "server", r->server->text().trimmed().toUtf8().constData());
		obs_data_set_string(ss, "key", r->key->text().trimmed().toUtf8().constData());
		r->svc = obs_service_create("rtmp_custom", r->name, ss, nullptr);
		obs_data_release(ss);

		r->out = obs_output_create("rtmp_output", r->name, nullptr, nullptr);
		obs_output_set_service(r->out, r->svc);
		obs_output_set_video_encoder(r->out, v);
		obs_output_set_audio_encoder(r->out, a, 0);

		// Anti-drop tuning: be patient before dropping frames, reconnect hard.
		obs_data_t *os = obs_data_create();
		obs_data_set_int(os, "drop_threshold_ms", 2000);
		obs_data_set_int(os, "pframe_drop_threshold_ms", 2500);
		obs_data_set_int(os, "max_shutdown_time_sec", 30);
		obs_data_set_bool(os, "new_socket_loop_enabled", true);
		obs_data_set_bool(os, "low_latency_mode_enabled", false);
		obs_data_set_bool(os, "dyn_bitrate", false);
		obs_output_update(r->out, os);
		obs_data_release(os);
		obs_output_set_reconnect_settings(r->out, 25, 3);

		r->lastBytes = 0;
		r->lastNs = os_gettime_ns();
		if (!obs_output_start(r->out)) {
			const char *e = obs_output_get_last_error(r->out);
			r->stats->setText(QString("Failed: %1").arg(e ? e : "unknown error"));
			release(r);
		} else {
			r->toggle->setText("Stop");
		}
		obs_output_release(main);
	}

	void stop(Row *r)
	{
		if (r->out) obs_output_stop(r->out);
	}

	void stopAll()
	{
		for (auto *r : rows) stop(r);
	}

	void release(Row *r)
	{
		if (r->out) { obs_output_release(r->out); r->out = nullptr; }
		if (r->svc) { obs_service_release(r->svc); r->svc = nullptr; }
		r->toggle->setText("Start");
	}

	void startEnabled()
	{
		for (auto *r : rows)
			if (r->enabled->isChecked() && !r->key->text().isEmpty()) start(r);
	}

	void tick()
	{
		for (auto *r : rows) {
			if (!r->out) continue;
			if (!obs_output_active(r->out)) {
				// ended (user stop, or error after all reconnects)
				const char *e = obs_output_get_last_error(r->out);
				r->stats->setText(e && *e ? QString("Stopped: %1").arg(e) : "Idle");
				release(r);
				continue;
			}
			uint64_t now = os_gettime_ns();
			uint64_t bytes = obs_output_get_total_bytes(r->out);
			double secs = (now - r->lastNs) / 1e9;
			double kbps = secs > 0 ? (bytes - r->lastBytes) * 8.0 / 1000.0 / secs : 0;
			r->lastBytes = bytes;
			r->lastNs = now;
			int dropped = obs_output_get_frames_dropped(r->out);
			int total = obs_output_get_total_frames(r->out);
			double pct = total > 0 ? 100.0 * dropped / total : 0.0;
			r->stats->setText(QString("LIVE  %1 kbps | dropped %2 (%3%) | congestion %4% | connect %5 ms")
						  .arg((int)kbps)
						  .arg(dropped)
						  .arg(pct, 0, 'f', 1)
						  .arg((int)(obs_output_get_congestion(r->out) * 100))
						  .arg(obs_output_get_connect_time_ms(r->out)));
		}
	}
};

static MultiStreamDock *g_dock = nullptr;

static void on_event(enum obs_frontend_event e, void *)
{
	if (!g_dock) return;
	switch (e) {
	case OBS_FRONTEND_EVENT_STREAMING_STARTED:
		g_dock->startEnabled();
		break;
	case OBS_FRONTEND_EVENT_STREAMING_STOPPING:
	case OBS_FRONTEND_EVENT_EXIT:
		g_dock->stopAll();
		break;
	default:
		break;
	}
}

bool obs_module_load(void)
{
	g_dock = new MultiStreamDock();
	obs_frontend_add_dock_by_id("obs_multistream", "Multistream", g_dock);
	obs_frontend_add_event_callback(on_event, nullptr);
	return true;
}

void obs_module_unload(void)
{
	obs_frontend_remove_event_callback(on_event, nullptr);
	if (g_dock) g_dock->save();
}
