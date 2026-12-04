#define _GNU_SOURCE
#include "oxwc.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <inttypes.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <wayland-server-core.h>

#define IPC_MAX_QUEUED (4u * 1024 * 1024)
#define IPC_MAX_STRING 1024
#define IPC_STATE_INTERVAL_MS 16

typedef enum { IPC_SUMMARY, IPC_WINDOWS, IPC_GEOMETRY } ipc_detail;

struct ipc_watch {
	char *output;
	ipc_detail detail;
	size_t readers;
	char *last_state;
};

static void ipc_client_close(oxwc_ipc_client *client) {
	oxwc_server *server = client->server;
	for (int i = 0; i < server->ipc_client_count; i++) {
		if (server->ipc_clients[i] != client) continue;
		memmove(&server->ipc_clients[i], &server->ipc_clients[i + 1],
		        (server->ipc_client_count - i - 1) * sizeof(oxwc_ipc_client *));
		server->ipc_client_count--;
		break;
	}
	if (client->source) wl_event_source_remove(client->source);
	close(client->fd);
	free(client->out);
	if (client->subscribed && --server->ipc_subscriber_count == 0) {
		for (int i = 0; i < server->output_count; i++)
			server->output_states[i].last_output_event[0] = 0;
	}
	if (client->watch && --server->ipc_watch_count == 0) {
		if (server->ipc_state_pending) {
			wl_event_source_timer_update(server->ipc_state_timer, 0);
			server->ipc_state_pending = false;
		}
		server->ipc_metadata_pending = false;
	}
	if (client->watch && --client->watch->readers == 0) {
		free(client->watch->output);
		free(client->watch->last_state);
		free(client->watch);
	}
	free(client);
}

static void ipc_send(oxwc_ipc_client *client, const char *line) {
	if (client->failed) return;
	size_t len = strlen(line) + 1;
	size_t pending = client->out_size - client->out_offset;
	if (len > IPC_MAX_QUEUED - pending) {
		client->failed = true;
		wl_event_source_fd_update(client->source, WL_EVENT_WRITABLE);
		return;
	}

	if (client->out_size + len > client->out_capacity) {
		if (client->out_offset) memmove(client->out, client->out + client->out_offset, pending);
		client->out_size = pending;
		client->out_offset = 0;
		if (pending + len > client->out_capacity) {
			size_t capacity = client->out_capacity ? client->out_capacity : 4096;
			while (capacity < pending + len) capacity *= 2;
			char *out = realloc(client->out, capacity);
			if (!out) {
				client->failed = true;
				wl_event_source_fd_update(client->source, WL_EVENT_WRITABLE);
				return;
			}
			client->out = out;
			client->out_capacity = capacity;
		}
	}

	memcpy(client->out + client->out_size, line, len - 1);
	client->out_size += len;
	client->out[client->out_size - 1] = '\n';
	wl_event_source_fd_update(client->source, WL_EVENT_READABLE | WL_EVENT_WRITABLE);
}

static bool ipc_flush(oxwc_ipc_client *client) {
	while (client->out_offset < client->out_size) {
		ssize_t n = send(client->fd, client->out + client->out_offset,
		                 client->out_size - client->out_offset, MSG_NOSIGNAL);
		if (n < 0 && errno == EINTR) continue;
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			if (client->closing) wl_event_source_fd_update(client->source, WL_EVENT_WRITABLE);
			return true;
		}
		if (n <= 0) return false;
		client->out_offset += (size_t)n;
	}
	client->out_size = 0;
	client->out_offset = 0;
	wl_event_source_fd_update(client->source, WL_EVENT_READABLE);
	return !client->closing;
}

static const char *json_bool(bool value) {
	return value ? "true" : "false";
}

static void json_string(FILE *json, const char *value) {
	const unsigned char *p = (const unsigned char *)(value ? value : "");
	const unsigned char *end = p + strnlen((const char *)p, IPC_MAX_STRING);
	fputc('"', json);
	while (p < end) {
		unsigned char byte = *p;
		if (byte == '"' || byte == '\\') {
			fputc('\\', json);
			fputc(byte, json);
			p++;
		} else if (byte < 0x20) {
			fprintf(json, "\\u%04x", byte);
			p++;
		} else if (byte < 0x80) {
			fputc(byte, json);
			p++;
		} else {
			int bytes = byte >= 0xc2 && byte <= 0xdf ? 2 :
			            byte >= 0xe0 && byte <= 0xef ? 3 :
			            byte >= 0xf0 && byte <= 0xf4 ? 4 : 0;
			if (bytes && end - p < bytes) break;
			bool valid = bytes != 0;
			for (int i = 1; i < bytes; i++) {
				if ((p[i] & 0xc0) != 0x80) valid = false;
			}
			if (bytes >= 3 && ((byte == 0xe0 && p[1] < 0xa0) ||
			    (byte == 0xed && p[1] >= 0xa0) || (byte == 0xf0 && p[1] < 0x90) ||
			    (byte == 0xf4 && p[1] >= 0x90))) valid = false;
			if (valid) {
				fwrite(p, 1, (size_t)bytes, json);
				p += bytes;
			} else {
				fputs("\\ufffd", json);
				p++;
			}
		}
	}
	fputc('"', json);
}

static void json_nullable_string(FILE *json, const char *value) {
	if (value) json_string(json, value);
	else fputs("null", json);
}

static bool output_matches(const owl_output *output, const char *name) {
	return !name || (output && output->name && strcmp(output->name, name) == 0);
}

static char *ipc_state_json(oxwc_server *server, const char *output_name, ipc_detail detail) {
	char *text = NULL;
	size_t length;
	FILE *json = open_memstream(&text, &length);
	if (!json) return NULL;

	fprintf(json, "{\"type\":\"state\",\"version\":1,\"config_generation\":%" PRIu64
	              ",\"gaps_enabled\":%s,\"locked\":%s,\"active_output\":",
	        server->ipc_config_generation, json_bool(server->gaps_enabled),
	        json_bool(owl_display_is_locked(server->display)));
	json_nullable_string(json, server->active_output ? server->active_output->name : NULL);
	fputs(",\"outputs\":[", json);
	bool first_output = true;
	for (int i = 0; i < server->output_count; i++) {
		oxwc_output_state *state = &server->output_states[i];
		owl_output *output = state->output;
		if (!output_matches(output, output_name)) continue;
		int clients[OXWC_MAX_TAGS] = {0};
		unsigned int urgent_tags = 0;
		for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
			if (t->output != output) continue;
			if (t->window->urgent) urgent_tags |= t->tags;
			for (int tag = 0; tag < server->config.tag_count; tag++) {
				if (t->tags & (1u << tag)) clients[tag]++;
			}
		}
		if (!first_output) fputc(',', json);
		first_output = false;
		fputs("{\"name\":", json);
		json_string(json, output->name);
		rect area = server_get_usable_area(server, output);
		fprintf(json, ",\"usable_area\":{\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d}",
		        area.x, area.y, area.w, area.h);
		fprintf(json, ",\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d,"
		              "\"pixel_width\":%d,\"pixel_height\":%d,\"scale\":%.6g,"
		              "\"refresh_mhz\":%d,\"powered\":%s,\"focused_window\":",
		        output->x, output->y, output->width, output->height,
		        output->pixel_width, output->pixel_height, (double)output->scale,
		        owl_output_get_refresh_mhz(output), json_bool(!owl_output_is_powered_off(output)));
		oxwc_toplevel *focused = state->focused;
		if (focused && !(focused->tags & state->tagset)) focused = NULL;
		if (focused) {
			fprintf(json, "%" PRIu64, focused->ipc_id);
		} else {
			fputs("null", json);
		}
		fputs(",\"focused_title\":", json);
		json_nullable_string(json, focused ? focused->window->title : NULL);
		fputs(",\"focused_app_id\":", json);
		json_nullable_string(json, focused ? focused->window->app_id : NULL);
		fputs(",\"layout\":", json);
		oxwc_layout layout = server_output_layout(server, state);
		json_string(json, config_layout_name(layout));
		fputs(",\"layout_symbol\":", json);
		json_string(json, server->config.layout_symbols[layout]);
		fputs(",\"workspaces\":[", json);
		for (int tag = 0; tag < server->config.tag_count; tag++) {
			if (tag) fputc(',', json);
			fprintf(json, "{\"id\":%d,\"name\":", tag + 1);
			json_string(json, server->config.tag_names[tag]);
			fprintf(json, ",\"selected\":%s,\"window_count\":%d,\"urgent\":%s,\"layout\":",
			        json_bool((state->tagset & (1u << tag)) != 0), clients[tag],
			        json_bool((urgent_tags & (1u << tag)) != 0));
			json_string(json, config_layout_name(state->tag_states[tag].layout));
			fputc('}', json);
		}
		fputs("]}", json);
	}
	fputc(']', json);
	if (detail != IPC_SUMMARY) fputs(",\"windows\":[", json);
	bool first_window = true;
	for (oxwc_toplevel *t = detail == IPC_SUMMARY ? NULL : server->toplevels; t; t = t->next) {
		if (!output_matches(t->output, output_name)) continue;
		oxwc_output_state *state = NULL;
		for (int i = 0; i < server->output_count; i++) {
			if (server->output_states[i].output == t->output) state = &server->output_states[i];
		}
		owl_window *window = t->window;
		bool visible = state && (t->tags & state->tagset);
		if (!first_window) fputc(',', json);
		first_window = false;
		fprintf(json, "{\"id\":%" PRIu64 ",\"app_id\":", t->ipc_id);
		json_string(json, window->app_id);
		fputs(",\"title\":", json);
		json_string(json, window->title);
		fputs(",\"output\":", json);
		json_nullable_string(json, t->output ? t->output->name : NULL);
		fprintf(json, ",\"focused\":%s,\"visible\":%s,\"floating\":%s,\"fullscreen\":%s,"
		              "\"xwayland\":%s,\"urgent\":%s",
		        json_bool(visible && state->output == server->active_output && state->focused == t),
		        json_bool(visible), json_bool(t->is_floating), json_bool(t->is_fullscreen),
		        json_bool(window->xwayland), json_bool(window->urgent));
		if (detail == IPC_GEOMETRY) {
			fputs(",\"geometry\":", json);
			if (visible) {
				fprintf(json, "{\"x\":%d,\"y\":%d,\"width\":%d,\"height\":%d}",
				        window->x, window->y, window->width, window->height);
			} else {
				fputs("null", json);
			}
		}
		fputs(",\"workspaces\":[", json);
		bool first = true;
		for (int tag = 0; tag < server->config.tag_count; tag++) {
			if (!(t->tags & (1u << tag))) continue;
			fprintf(json, "%s%d", first ? "" : ",", tag + 1);
			first = false;
		}
		fputs("]}", json);
	}
	if (detail != IPC_SUMMARY) fputc(']', json);
	fputc('}', json);
	if (fclose(json) == 0) return text;
	free(text);
	return NULL;
}

static int ipc_publish_state(void *data) {
	oxwc_server *server = data;
	bool metadata = server->ipc_metadata_pending;
	server->ipc_state_pending = false;
	server->ipc_metadata_pending = false;
	if (!server->ipc_watch_count) return 0;
	struct ipc_watch *views[OXWC_MAX_IPC_CLIENTS];
	int count = 0;
	for (int i = 0; i < server->ipc_client_count; i++) {
		struct ipc_watch *view = server->ipc_clients[i]->watch;
		if (!view || (!metadata && view->detail != IPC_GEOMETRY)) continue;
		int found = 0;
		while (found < count && views[found] != view) found++;
		if (found < count) continue;
		views[count++] = view;
		char *state = ipc_state_json(server, view->output, view->detail);
		if (!state) continue;
		if (view->last_state && strcmp(state, view->last_state) == 0) {
			free(state);
			continue;
		}
		free(view->last_state);
		view->last_state = state;
		for (int j = i; j < server->ipc_client_count; j++) {
			oxwc_ipc_client *client = server->ipc_clients[j];
			if (client->watch == view) ipc_send(client, state);
		}
	}
	return 0;
}

static void ipc_schedule_state(oxwc_server *server) {
	if (server->ipc_state_pending) return;
	if (!server->ipc_state_timer) {
		server->ipc_state_timer = wl_event_loop_add_timer(owl_display_get_event_loop(server->display),
		                                                 ipc_publish_state, server);
	}
	if (server->ipc_state_timer) {
		server->ipc_state_pending =
			wl_event_source_timer_update(server->ipc_state_timer, IPC_STATE_INTERVAL_MS) == 0;
	}
}

void ipc_geometry_changed(oxwc_server *server) {
	if (!server->ipc_watch_count || server->ipc_state_pending) return;
	for (int i = 0; i < server->ipc_client_count; i++) {
		struct ipc_watch *view = server->ipc_clients[i]->watch;
		if (view && view->detail == IPC_GEOMETRY) {
			ipc_schedule_state(server);
			return;
		}
	}
}

void ipc_state_changed(oxwc_server *server) {
	if (!server->ipc_watch_count) return;
	server->ipc_metadata_pending = true;
	ipc_schedule_state(server);
}

static void ipc_send_windows(oxwc_ipc_client *client) {
	oxwc_server *server = client->server;
	for (oxwc_toplevel *t = server->toplevels; t; t = t->next) {
		char line[768];
		snprintf(line, sizeof(line), "window\t%s\t%s",
		         t->window->app_id ? t->window->app_id : "",
		         t->window->title ? t->window->title : "");
		ipc_send(client, line);
	}
	ipc_send(client, "end");
}

static void ipc_send_outputs(oxwc_ipc_client *client) {
	oxwc_server *server = client->server;
	for (int i = 0; i < server->output_count; i++) {
		oxwc_output_state *state = &server->output_states[i];
		if (!state->output || !state->output->name) continue;
		char line[512];
		server_format_output(server, state, line, sizeof(line));
		ipc_send(client, line);
	}
}

static void ipc_send_keybinds(oxwc_ipc_client *client, bool structured) {
	oxwc_server *server = client->server;
	char *text = NULL;
	size_t length;
	FILE *json = structured ? open_memstream(&text, &length) : NULL;
	if (structured && !json) {
		ipc_send(client, "{\"type\":\"error\",\"error\":\"keybinds unavailable\"}");
		return;
	}
	if (json) fprintf(json, "{\"type\":\"keybinds\",\"version\":1,\"config_generation\":%" PRIu64
	                        ",\"keybinds\":[", server->ipc_config_generation);
	for (int i = 0; i < server->config.keybind_count; i++) {
		oxwc_keybind *kb = &server->config.keybinds[i];
		char keys[256] = "";
		for (int k = 0; k < kb->key_count; k++) {
			char name[64];
			xkb_keysym_get_name(kb->keys[k].key, name, sizeof(name));
			char part[128];
			snprintf(part, sizeof(part), "%s%s%s%s%s%s",
			         k > 0 ? " " : "",
			         (kb->keys[k].mods & OWL_MOD_SUPER) ? "super+" : "",
			         (kb->keys[k].mods & OWL_MOD_ALT) ? "alt+" : "",
			         (kb->keys[k].mods & OWL_MOD_CTRL) ? "ctrl+" : "",
			         (kb->keys[k].mods & OWL_MOD_SHIFT) ? "shift+" : "",
			         name);
			strncat(keys, part, sizeof(keys) - strlen(keys) - 1);
		}

		char arg[256] = "";
		if (kb->action == ACTION_SPAWN && kb->arg.cmd) {
			snprintf(arg, sizeof(arg), "%s", kb->arg.cmd);
		} else if (kb->action == ACTION_SET_LAYOUT) {
			snprintf(arg, sizeof(arg), "%s", config_layout_name((oxwc_layout)kb->arg.i));
		} else if (kb->arg.i != 0) {
			snprintf(arg, sizeof(arg), "%d", kb->arg.i);
		}

		if (json) {
			if (i) fputc(',', json);
			fputs("{\"keys\":", json);
			json_string(json, keys);
			fputs(",\"action\":", json);
			json_string(json, config_action_name(kb->action));
			fputs(",\"argument\":", json);
			const char *argument = kb->action == ACTION_LUA ? "" : arg;
			if (kb->action == ACTION_SPAWN && kb->arg.cmd) argument = kb->arg.cmd;
			json_string(json, argument);
			fputs(",\"description\":", json);
			json_string(json, kb->description);
			fputc('}', json);
		} else {
			char line[768];
			snprintf(line, sizeof(line), "bind\t%s\t%s\t%s\t%s", keys,
			         config_action_name(kb->action), arg, kb->description ? kb->description : "");
			ipc_send(client, line);
		}
	}
	if (json) {
		fputs("]}", json);
		if (fclose(json) == 0) ipc_send(client, text);
		else ipc_send(client, "{\"type\":\"error\",\"error\":\"keybinds unavailable\"}");
		free(text);
	} else {
		ipc_send(client, "end");
	}
}

static bool ipc_send_state(oxwc_ipc_client *client, bool watch, const char *output, ipc_detail detail) {
	oxwc_server *server = client->server;
	char *state = ipc_state_json(server, output, detail);
	if (!state) goto fail;
	if (watch) {
		for (int i = 0; i < server->ipc_client_count; i++) {
			struct ipc_watch *view = server->ipc_clients[i]->watch;
			if (!view || view->detail != detail) continue;
			if ((!output && !view->output) || (output && view->output && strcmp(output, view->output) == 0)) {
				client->watch = view;
				break;
			}
		}
		if (!client->watch) {
			struct ipc_watch *view = calloc(1, sizeof(*view));
			if (!view) goto fail;
			if (output && !(view->output = strdup(output))) {
				free(view);
				goto fail;
			}
			view->detail = detail;
			view->last_state = state;
			client->watch = view;
		}
		client->watch->readers++;
		server->ipc_watch_count++;
	}
	ipc_send(client, state);
	if (!watch || client->watch->last_state != state) free(state);
	return watch;

fail:
	free(state);
	ipc_send(client, "{\"type\":\"error\",\"error\":\"state unavailable\"}");
	return false;
}

/**
 * returns true to keep the connection open
 */
static bool ipc_handle_line(oxwc_ipc_client *client, char *line) {
	oxwc_server *server = client->server;

	char *saveptr = NULL;
	char *cmd = strtok_r(line, " \t", &saveptr);
	if (!cmd) return true;

	if (strcmp(cmd, "get-version") == 0) {
		ipc_send(client, "{\"type\":\"version\",\"version\":1,"
		                 "\"commands\":[\"get-version\",\"get-state\",\"watch\",\"get-output\","
		                 "\"watch-output\",\"get-keybinds\",\"control\"]}");
		return client->subscribed;
	}
	if (strcmp(cmd, "get-state") == 0) {
		ipc_send_state(client, false, NULL, IPC_GEOMETRY);
		return client->subscribed;
	}
	if (strcmp(cmd, "watch") == 0 && !client->subscribed) return ipc_send_state(client, true, NULL, IPC_GEOMETRY);
	if (strcmp(cmd, "get-output") == 0 || strcmp(cmd, "watch-output") == 0) {
		bool watch = strcmp(cmd, "watch-output") == 0;
		const char *output = strtok_r(NULL, " \t", &saveptr);
		const char *mode = strtok_r(NULL, " \t", &saveptr);
		ipc_detail detail = IPC_SUMMARY;
		if (mode && strcmp(mode, "windows") == 0) detail = IPC_WINDOWS;
		else if (mode && strcmp(mode, "geometry") == 0) detail = IPC_GEOMETRY;
		else if (mode && strcmp(mode, "summary") != 0) output = NULL;
		if (!output || (watch && client->subscribed) || strtok_r(NULL, " \t", &saveptr)) {
			ipc_send(client, "{\"type\":\"error\",\"error\":\"expected output name and optional summary, windows, or geometry\"}");
			return client->subscribed;
		}
		return ipc_send_state(client, watch, output, detail) || client->subscribed;
	}
	if (strcmp(cmd, "get-keybinds") == 0) {
		ipc_send_keybinds(client, true);
		return client->subscribed;
	}
	if (strcmp(cmd, "control") == 0) {
		char *action = strtok_r(NULL, " \t", &saveptr);
		char *args[4];
		int count = 0;
		while (count < 4) {
			args[count] = strtok_r(NULL, " \t", &saveptr);
			if (!args[count]) break;
			count++;
		}
		const char *error = action ? server_ipc_control(server, action, args, count) : "missing control";
		if (!error) {
			ipc_send(client, "{\"type\":\"result\",\"ok\":true}");
		} else {
			char reply[128];
			/* Control errors are fixed messages from the server. */
			snprintf(reply, sizeof(reply), "{\"type\":\"result\",\"ok\":false,\"error\":\"%s\"}", error);
			ipc_send(client, reply);
		}
		return client->subscribed;
	}

	if (strcmp(cmd, "subscribe") == 0) {
		if (!client->subscribed) server->ipc_subscriber_count++;
		client->subscribed = true;
		ipc_send(client, "ok");
		oxwc_layout l = server_current_layout(server);
		char buf[256];
		snprintf(buf, sizeof(buf), "layout %s %s", config_layout_name(l),
		         server->config.layout_symbols[l] ? server->config.layout_symbols[l] : "");
		ipc_send(client, buf);
		ipc_send_outputs(client);
		return true;
	}

	if (strcmp(cmd, "layout") == 0) {
		oxwc_layout l = server_current_layout(server);
		char buf[256];
		snprintf(buf, sizeof(buf), "layout %s %s", config_layout_name(l),
		         server->config.layout_symbols[l] ? server->config.layout_symbols[l] : "");
		ipc_send(client, buf);
		return client->subscribed;
	}

	if (strcmp(cmd, "outputs") == 0) {
		ipc_send_outputs(client);
		return client->subscribed;
	}

	if (strcmp(cmd, "windows") == 0) {
		ipc_send_windows(client);
		return client->subscribed;
	}

	if (strcmp(cmd, "keybinds") == 0) {
		ipc_send_keybinds(client, false);
		return client->subscribed;
	}

	if (strcmp(cmd, "reload") == 0) {
		bool ok = config_reload(server);
		if (ok) server_apply_config(server);
		ipc_send(client, ok ? "ok" : "error config failed to load");
		return client->subscribed;
	}

	if (strcmp(cmd, "dispatch") == 0) {
		char *action_name = strtok_r(NULL, " \t", &saveptr);
		char *rest = strtok_r(NULL, "", &saveptr);
		oxwc_action action = config_action_from_name(action_name);
		if (action == ACTION_NONE) {
			ipc_send(client, "error unknown action");
			return client->subscribed;
		}
		int32_t int_arg = 0;
		if (rest) {
			char *end = NULL;
			long v = strtol(rest, &end, 10);
			if (end && *end == '\0') int_arg = (int32_t)v;
		}
		bool ok = server_dispatch(server, action, int_arg, rest);
		ipc_send(client, ok ? "ok" : "error dispatch failed");
		return client->subscribed;
	}

	ipc_send(client, "error unknown command");
	return client->subscribed;
}

static bool ipc_read(oxwc_ipc_client *client) {
	ssize_t n = recv(client->fd, client->buf + client->buf_len,
	                 sizeof(client->buf) - client->buf_len - 1, 0);
	if (n <= 0) {
		if (n < 0 && (errno == EAGAIN || errno == EINTR)) return true;
		client->closing = true;
		return n == 0;
	}
	if (client->watch || memchr(client->buf + client->buf_len, '\0', (size_t)n)) return false;
	client->buf_len += (size_t)n;
	client->buf[client->buf_len] = '\0';

	char *start = client->buf;
	char *nl;
	while ((nl = strchr(start, '\n')) != NULL) {
		*nl = '\0';
		if (!ipc_handle_line(client, start)) {
			client->closing = true;
			return true;
		}
		if (client->watch) return nl + 1 == client->buf + client->buf_len;
		start = nl + 1;
	}

	size_t remaining = client->buf_len - (size_t)(start - client->buf);
	memmove(client->buf, start, remaining);
	client->buf_len = remaining;
	return client->buf_len < sizeof(client->buf) - 1;
}

static int ipc_client_ready(int fd, uint32_t mask, void *data) {
	oxwc_ipc_client *client = data;
	if (client->failed || (mask & WL_EVENT_ERROR) ||
	    (!client->closing && (mask & (WL_EVENT_READABLE | WL_EVENT_HANGUP)) && !ipc_read(client)) ||
	    client->failed || !ipc_flush(client) || (mask & WL_EVENT_HANGUP)) {
		ipc_client_close(client);
	}
	return 0;
}

static int ipc_accept(int fd, uint32_t mask, void *data) {
	oxwc_server *server = data;

	int client_fd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
	if (client_fd < 0) return 0;

	struct ucred credentials;
	socklen_t size = sizeof(credentials);
	if (server->ipc_client_count >= OXWC_MAX_IPC_CLIENTS ||
	    getsockopt(client_fd, SOL_SOCKET, SO_PEERCRED, &credentials, &size) < 0 ||
	    credentials.uid != geteuid()) {
		close(client_fd);
		return 0;
	}

	oxwc_ipc_client *client = calloc(1, sizeof(oxwc_ipc_client));
	if (!client) {
		close(client_fd);
		return 0;
	}
	client->server = server;
	client->fd = client_fd;

	struct wl_event_loop *loop = owl_display_get_event_loop(server->display);
	client->source = wl_event_loop_add_fd(loop, client_fd, WL_EVENT_READABLE, ipc_client_ready, client);
	if (!client->source) {
		close(client_fd);
		free(client);
		return 0;
	}
	server->ipc_clients[server->ipc_client_count++] = client;
	return 0;
}

bool ipc_init(oxwc_server *server) {
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	if (!runtime) runtime = "/tmp";
	const char *socket_name = owl_display_get_socket(server->display);
	if (!socket_name) socket_name = "wayland-0";

	if (asprintf(&server->ipc_path, "%s/oxwc-%s.sock", runtime, socket_name) < 0) {
		server->ipc_path = NULL;
		return false;
	}

	server->ipc_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (server->ipc_fd < 0) {
		fprintf(stderr, "oxwc: ipc socket failed: %s\n", strerror(errno));
		free(server->ipc_path);
		server->ipc_path = NULL;
		return false;
	}

	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	if (strlen(server->ipc_path) >= sizeof(addr.sun_path)) {
		fprintf(stderr, "oxwc: ipc socket path is too long\n");
		goto fail;
	}
	memcpy(addr.sun_path, server->ipc_path, strlen(server->ipc_path) + 1);
	unlink(server->ipc_path);

	if (bind(server->ipc_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		fprintf(stderr, "oxwc: ipc bind failed: %s\n", strerror(errno));
		goto fail;
	}

	struct wl_event_loop *loop = owl_display_get_event_loop(server->display);
	if (chmod(server->ipc_path, 0600) == 0 && listen(server->ipc_fd, 8) == 0) {
		server->ipc_source = wl_event_loop_add_fd(loop, server->ipc_fd, WL_EVENT_READABLE, ipc_accept, server);
	}
	if (!server->ipc_source) {
		fprintf(stderr, "oxwc: ipc listener failed: %s\n", strerror(errno));
		unlink(server->ipc_path);
		goto fail;
	}
	setenv("OXWC_SOCKET", server->ipc_path, 1);
	return true;

fail:
	close(server->ipc_fd);
	server->ipc_fd = -1;
	free(server->ipc_path);
	server->ipc_path = NULL;
	return false;
}

void ipc_cleanup(oxwc_server *server) {
	while (server->ipc_client_count > 0) {
		ipc_client_close(server->ipc_clients[0]);
	}
	if (server->ipc_state_timer) {
		wl_event_source_remove(server->ipc_state_timer);
		server->ipc_state_timer = NULL;
	}
	if (server->ipc_source) {
		wl_event_source_remove(server->ipc_source);
		server->ipc_source = NULL;
	}
	if (server->ipc_fd >= 0) {
		close(server->ipc_fd);
		server->ipc_fd = -1;
	}
	if (server->ipc_path) {
		unlink(server->ipc_path);
		free(server->ipc_path);
		server->ipc_path = NULL;
	}
}

void ipc_broadcast(oxwc_server *server, const char *fmt, ...) {
	if (!server || !server->ipc_subscriber_count) return;

	char line[1024];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof(line), fmt, ap);
	va_end(ap);

	for (int i = 0; i < server->ipc_client_count; i++) {
		oxwc_ipc_client *client = server->ipc_clients[i];
		if (client->subscribed) ipc_send(client, line);
	}
}
