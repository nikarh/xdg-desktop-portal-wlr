#include <errno.h>
#include <poll.h>
#include <string.h>
#include <sys/wait.h>
#include <pipewire/pipewire.h>
#include <wayland-client.h>
#include <unistd.h>

#include "logger.h"
#include "screencast.h"
#include "string_util.h"
#include "wlr_screencast.h"
#include "xdpw.h"

static struct xdpw_wlr_output *xdpw_wlr_output_first(struct wl_list *output_list) {
	struct xdpw_wlr_output *output, *tmp;
	wl_list_for_each_safe(output, tmp, output_list, link) {
		return output;
	}
	return NULL;
}

static pid_t spawn_chooser(const char *cmd, FILE **chooser_in_ptr, FILE **chooser_out_ptr) {
	int chooser_in[2]; // p -> c
	int chooser_out[2]; // c -> p

	if (pipe(chooser_in) == -1) {
		perror("pipe chooser_in");
		logprint(ERROR, "Failed to open pipe chooser_in");
		return -1;
	}
	if (pipe(chooser_out) == -1) {
		perror("pipe chooser_out");
		logprint(ERROR, "Failed to open pipe chooser_out");
		goto error_chooser_in;
	}

	logprint(TRACE,
		"exec chooser called: cmd %s, pipe chooser_in (%d,%d), pipe chooser_out (%d,%d)",
		cmd, chooser_in[0], chooser_in[1], chooser_out[0], chooser_out[1]);

	pid_t pid = fork();
	if (pid < 0) {
		perror("fork");
		goto error_chooser_out;
	} else if (pid == 0) {
		close(chooser_in[1]);
		close(chooser_out[0]);

		dup2(chooser_in[0], STDIN_FILENO);
		dup2(chooser_out[1], STDOUT_FILENO);
		close(chooser_in[0]);
		close(chooser_out[1]);

		execl("/bin/sh", "/bin/sh", "-c", cmd, NULL);

		perror("execl");
		_exit(127);
	}

	close(chooser_in[0]);
	close(chooser_out[1]);

	FILE *chooser_in_f = fdopen(chooser_in[1], "w");
	if (chooser_in_f == NULL) {
		close(chooser_in[1]);
		close(chooser_out[0]);
		return -1;
	}
	FILE *chooser_out_f = fdopen(chooser_out[0], "r");
	if (chooser_out_f == NULL) {
		fclose(chooser_in_f);
		close(chooser_out[0]);
		return -1;
	}

	*chooser_in_ptr = chooser_in_f;
	*chooser_out_ptr = chooser_out_f;

	return pid;

error_chooser_out:
	close(chooser_out[0]);
	close(chooser_out[1]);
error_chooser_in:
	close(chooser_in[0]);
	close(chooser_in[1]);
	return -1;
}

// Casts that run go on while the chooser is open: Wayland, PipeWire and timers are served until it answers or exits.
// D-Bus waits, so no session can be closed meanwhile; a window or output may go, setup_target checks the choice.
static void serve_casts_until_chooser_ends(struct xdpw_state *state, FILE *chooser_out) {
	struct pollfd pollfds[] = {
		{ .fd = fileno(chooser_out), .events = POLLIN },
		{ .fd = wl_display_get_fd(state->wl_display), .events = POLLIN },
		{ .fd = pw_loop_get_fd(state->pw_loop), .events = POLLIN },
		{ .fd = state->timer_poll_fd, .events = POLLIN },
	};
	while (true) {
		while (wl_display_prepare_read(state->wl_display) != 0) {
			wl_display_dispatch_pending(state->wl_display);
		}
		wl_display_flush(state->wl_display);

		int ret = poll(pollfds, sizeof(pollfds) / sizeof(pollfds[0]), -1);
		if (ret < 0) {
			wl_display_cancel_read(state->wl_display);
			if (errno == EINTR) {
				continue;
			}
			logprint(ERROR, "wlroots: poll while the chooser runs failed: %s", strerror(errno));
			return;
		}

		if (pollfds[1].revents & POLLIN) {
			wl_display_read_events(state->wl_display);
		} else {
			wl_display_cancel_read(state->wl_display);
		}
		wl_display_dispatch_pending(state->wl_display);
		if (pollfds[1].revents & (POLLHUP | POLLERR)) {
			// The main loop sees it too and ends
			return;
		}

		if (pollfds[2].revents & POLLIN) {
			pw_loop_iterate(state->pw_loop, 0);
		}
		if (pollfds[3].fd >= 0 && (pollfds[3].revents & POLLIN)) {
			xdpw_timer_dispatch(state);
		}
		wl_display_flush(state->wl_display);

		// An answer, or the chooser is gone
		if (pollfds[0].revents) {
			return;
		}
	}
}

static bool wait_chooser(pid_t pid) {
	int status;
	while (waitpid(pid, &status, 0) == -1) {
		if (errno != EINTR) {
			return false;
		}
	}
	if (WIFEXITED(status)) {
		return WEXITSTATUS(status) != 127;
	}
	return false;
}

static char *read_chooser_out(FILE *f) {
	char *name = NULL;
	size_t name_size = 0;
	ssize_t nread = getline(&name, &name_size, f);
	if (nread < 0) {
		if (!feof(f)) {
			perror("getline failed");
		}
		return NULL;
	}

	// Strip newline
	char *p = strchr(name, '\n');
	if (p != NULL) {
		*p = '\0';
	}

	return name;
}

static char *get_output_label(struct xdpw_wlr_output *output, enum xdpw_chooser_types chooser_type) {
	if (chooser_type == XDPW_CHOOSER_DMENU) {
		return format_str("Monitor: %s %s", output->name, output->description);
	} else {
		return format_str("Monitor: %s", output->name);
	}
}

static char *get_toplevel_label(struct xdpw_toplevel *toplevel, enum xdpw_chooser_types chooser_type) {
	if (chooser_type == XDPW_CHOOSER_DMENU) {
		return format_str("Window: %s (%s)", toplevel->title, toplevel->identifier);
	} else {
		return format_str("Window: %s", toplevel->identifier);
	}
}

// A title may change while the chooser is open (Wayland is served then), so in a dmenu line only the identifier at its
// end names the window
static bool toplevel_is_selected(struct xdpw_toplevel *toplevel, enum xdpw_chooser_types chooser_type,
		const char *selected) {
	if (chooser_type != XDPW_CHOOSER_DMENU) {
		char *label = get_toplevel_label(toplevel, chooser_type);
		bool same = strcmp(selected, label) == 0;
		free(label);
		return same;
	}
	char *suffix = format_str(" (%s)", toplevel->identifier);
	size_t len = strlen(selected), suffix_len = strlen(suffix);
	bool same = strncmp(selected, "Window: ", strlen("Window: ")) == 0 && len >= suffix_len &&
		strcmp(selected + len - suffix_len, suffix) == 0;
	free(suffix);
	return same;
}

static bool wlr_chooser(const struct xdpw_chooser *chooser,
		struct xdpw_screencast_context *ctx, struct xdpw_screencast_target *target,
		uint32_t type_mask) {
	logprint(DEBUG, "wlroots: chooser called");

	FILE *chooser_in = NULL, *chooser_out = NULL;
	pid_t pid = spawn_chooser(chooser->cmd, &chooser_in, &chooser_out);
	if (pid < 0) {
		logprint(ERROR, "Failed to fork chooser");
		return false;
	}

	switch (chooser->type) {
	case XDPW_CHOOSER_DMENU:
		if (type_mask & MONITOR) {
			struct xdpw_wlr_output *out;
			wl_list_for_each(out, &ctx->output_list, link) {
				char *label = get_output_label(out, chooser->type);
				fprintf(chooser_in, "%s\n", label);
				free(label);
			}
		}
		if (type_mask & WINDOW) {
			struct xdpw_toplevel *toplevel;
			wl_list_for_each(toplevel, &ctx->toplevels, link) {
				char *label = get_toplevel_label(toplevel, chooser->type);
				fprintf(chooser_in, "%s\n", label);
				free(label);
			}
		}
		fclose(chooser_in);
		break;
	default:
		fclose(chooser_in);
	}

	serve_casts_until_chooser_ends(ctx->state, chooser_out);

	if (!wait_chooser(pid)) {
		fclose(chooser_out);
		return false;
	}

	char *selected_label = read_chooser_out(chooser_out);
	fclose(chooser_out);
	if (selected_label == NULL) {
		return true;
	}

	logprint(TRACE, "wlroots: chooser %s selects %s", chooser->cmd, selected_label);

	bool found = false;
	struct xdpw_wlr_output *out;
	wl_list_for_each(out, &ctx->output_list, link) {
		char *label = get_output_label(out, chooser->type);
		found = strcmp(selected_label, label) == 0;
		free(label);
		if (!found && chooser->type == XDPW_CHOOSER_SIMPLE) {
			// Compatibility with xdg-desktop-portal-wlr < v0.8.0
			found = strcmp(selected_label, out->name) == 0;
		}
		if (found) {
			target->type = MONITOR;
			target->output = out;
			break;
		}
	}

	struct xdpw_toplevel *toplevel;
	wl_list_for_each(toplevel, &ctx->toplevels, link) {
		if (found) {
			break;
		}
		found = toplevel_is_selected(toplevel, chooser->type, selected_label);
		if (found) {
			target->type = WINDOW;
			target->toplevel = toplevel;
			break;
		}
	}

	if (!found) {
		logprint(ERROR, "wlroots: chooser %s selected unknown target: %s", chooser->cmd, selected_label);
		// Most likely closed or unplugged while the chooser was open
		target->chosen_gone = selected_label[0] != '\0';
	}

	free(selected_label);

	return true;
}

static bool wlr_chooser_default(struct xdpw_screencast_context *ctx, struct xdpw_screencast_target *target, uint32_t type_mask) {
	logprint(DEBUG, "wlroots: chooser called");

	const struct xdpw_chooser default_chooser[] = {
		{XDPW_CHOOSER_SIMPLE, "slurp -f 'Monitor: %o' -or"},
		{XDPW_CHOOSER_DMENU, "wmenu -p 'Select a source to share:' -l 10"},
		{XDPW_CHOOSER_DMENU, "wofi -d -n --prompt='Select a source to share:'"},
		{XDPW_CHOOSER_DMENU, "rofi -dmenu -p 'Select a source to share:'"},
		{XDPW_CHOOSER_DMENU, "bemenu --prompt='Select a source to share:'"},
		{XDPW_CHOOSER_DMENU, "mew -l 10 -p 'Select a source to share:'"},
		{XDPW_CHOOSER_DMENU, "fuzzel -d -l 10 -p 'Select a source to share:'"},
	};

	size_t N = sizeof(default_chooser)/sizeof(default_chooser[0]);
	bool ret;
	for (size_t i = 0; i<N; i++) {
		const struct xdpw_chooser *chooser = &default_chooser[i];
		if (chooser->type == XDPW_CHOOSER_SIMPLE && type_mask != MONITOR) {
			continue;
		}
		ret = wlr_chooser(chooser, ctx, target, type_mask);
		if (!ret) {
			logprint(DEBUG, "wlroots: chooser %s failed. Trying next one.",
					default_chooser[i].cmd);
			continue;
		}
		return target->output || target->toplevel;
	}
	return false;
}

bool xdpw_wlr_target_chooser(struct xdpw_screencast_context *ctx, struct xdpw_screencast_target *target, uint32_t type_mask) {
	switch (ctx->state->config->screencast_conf.chooser_type) {
	case XDPW_CHOOSER_DEFAULT:
		return wlr_chooser_default(ctx, target, type_mask);
	case XDPW_CHOOSER_NONE:
		target->type = MONITOR;
		if (ctx->state->config->screencast_conf.output_name) {
			target->output = xdpw_wlr_output_find_by_name(&ctx->output_list, ctx->state->config->screencast_conf.output_name);
		} else {
			target->output = xdpw_wlr_output_first(&ctx->output_list);
		}
		return target->output != NULL;
	case XDPW_CHOOSER_DMENU:
	case XDPW_CHOOSER_SIMPLE:;
		if (!ctx->state->config->screencast_conf.chooser_cmd) {
			logprint(ERROR, "wlroots: no chooser given");
			goto end;
		}
		struct xdpw_chooser chooser = {
			ctx->state->config->screencast_conf.chooser_type,
			ctx->state->config->screencast_conf.chooser_cmd
		};
		logprint(DEBUG, "wlroots: chooser %s (%d)", chooser.cmd, chooser.type);
		bool ret = wlr_chooser(&chooser, ctx, target, type_mask);
		if (!ret) {
			logprint(ERROR, "wlroots: chooser %s failed", chooser.cmd);
			goto end;
		}
		return target->output || target->toplevel;
	}
end:
	return false;
}
