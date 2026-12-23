/* AndrathWM - process spawning
 * See LICENSE file for copyright and license details. */

#include <assert.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include "spawn.h"
#include "awm.h"
#include "wmstate.h"
#include "client.h"
#include "monitor.h"
#include "xrdb.h"
#include "config.h"

/* autostart script filenames */
static const char autostartblocksh[] = "autostart_blocking.sh";
static const char autostartsh[]      = "autostart.sh";
static const char awmdir[]           = "awm";
static const char localshare[]       = ".local/share";

/* Run an autostart script via /bin/sh, passing the path as a single argv
 * element so HOME/XDG_DATA_HOME values containing spaces or shell
 * metacharacters cannot alter the command.  Blocking scripts are waited
 * for; non-blocking ones are detached into their own session. */
static void
run_autostart_script(const char *path, int blocking)
{
	struct sigaction sa, oldsa;
	pid_t            pid;
	int              status;

	pid = fork();
	if (pid == 0) {
		if (!blocking)
			setsid();
		execl("/bin/sh", "sh", path, (char *) NULL);
		_exit(1);
	}
	if (pid < 0) {
		awm_error("runautostart: fork: %s", strerror(errno));
		return;
	}
	if (!blocking)
		return;

	/* The WM ignores SIGCHLD (auto-reap); restore the default disposition
	 * around waitpid so a blocking script actually blocks. */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = SIG_DFL;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGCHLD, &sa, &oldsa);
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	sigaction(SIGCHLD, &oldsa, NULL);
}

void
runautostart(void)
{
	char       *pathpfx;
	char       *path;
	char       *xdgdatahome;
	char       *home;
	struct stat sb;

	if ((home = getenv("HOME")) == NULL)
		/* this is almost impossible */
		return;

	/* if $XDG_DATA_HOME is set and not empty, use $XDG_DATA_HOME/awm,
	 * otherwise use ~/.local/share/awm as autostart script directory
	 */
	xdgdatahome = getenv("XDG_DATA_HOME");
	if (xdgdatahome != NULL && *xdgdatahome != '\0') {
		/* space for path segments, separators and nul */
		pathpfx = ecalloc(1, strlen(xdgdatahome) + strlen(awmdir) + 2);

		if (snprintf(pathpfx, strlen(xdgdatahome) + strlen(awmdir) + 2,
		        "%s/%s", xdgdatahome, awmdir) < 0) {
			free(pathpfx);
			return;
		}
	} else {
		/* space for path segments, separators and nul */
		pathpfx =
		    ecalloc(1, strlen(home) + strlen(localshare) + strlen(awmdir) + 3);

		if (snprintf(pathpfx,
		        strlen(home) + strlen(localshare) + strlen(awmdir) + 3,
		        "%s/%s/%s", home, localshare, awmdir) < 0) {
			free(pathpfx);
			return;
		}
	}

	/* check if the autostart script directory exists */
	if (!(stat(pathpfx, &sb) == 0 && S_ISDIR(sb.st_mode))) {
		/* the XDG conformant path does not exist or is no directory
		 * so we try ~/.awm instead
		 */
		char *pathpfx_new =
		    realloc(pathpfx, strlen(home) + strlen(awmdir) + 3);
		if (pathpfx_new == NULL) {
			free(pathpfx);
			return;
		}
		pathpfx = pathpfx_new;

		if (snprintf(pathpfx, strlen(home) + strlen(awmdir) + 3, "%s/.%s",
		        home, awmdir) < 0) {
			free(pathpfx);
			return;
		}
	}

	/* try the blocking script first */
	path = ecalloc(1, strlen(pathpfx) + strlen(autostartblocksh) + 2);
	if (snprintf(path, strlen(pathpfx) + strlen(autostartblocksh) + 2, "%s/%s",
	        pathpfx, autostartblocksh) < 0) {
		free(path);
		free(pathpfx);
		return;
	}

	if (access(path, X_OK) == 0)
		run_autostart_script(path, 1);

	/* now the non-blocking script */
	free(path);
	path = ecalloc(1, strlen(pathpfx) + strlen(autostartsh) + 2);
	if (snprintf(path, strlen(pathpfx) + strlen(autostartsh) + 2, "%s/%s",
	        pathpfx, autostartsh) < 0) {
		free(path);
		free(pathpfx);
		return;
	}

	if (access(path, X_OK) == 0)
		run_autostart_script(path, 0);

	free(pathpfx);
	free(path);
}

void
spawn(const Arg *arg)
{
	struct sigaction sa;
	pid_t            pid;

	assert(arg != NULL);
	assert(arg->v != NULL);

	if (arg->v == dmenucmd)
		dmenumon[0] = '0' + g_awm_selmon->num;
	pid = fork();
	if (pid == 0) {
#ifdef BACKEND_X11
		close(g_wm_backend->get_connection_fd(&g_plat));
#endif
		setsid();

		sigemptyset(&sa.sa_mask);
		sa.sa_flags   = 0;
		sa.sa_handler = SIG_DFL;
		sigaction(SIGCHLD, &sa, NULL);

		execvp(((char **) arg->v)[0], (char **) arg->v);
		awm_error(
		    "awm: execvp '%s' failed: %s", ((char **) arg->v)[0], strerror(errno));
		_exit(1);
	} else if (pid < 0) {
		awm_error("spawn: fork: %s", strerror(errno));
	}
}

void
spawnscratch(const Arg *arg)
{
	struct sigaction sa;
	pid_t            pid;

	assert(arg != NULL);
	assert(arg->v != NULL);
	assert(((char **) arg->v)[1] != NULL);
	pid = fork();
	if (pid == 0) {
#ifdef BACKEND_X11
		close(g_wm_backend->get_connection_fd(&g_plat));
#endif
		setsid();

		/* The WM ignores SIGCHLD; do not leak that disposition to the
		 * scratchpad program (ignored dispositions survive exec). */
		sigemptyset(&sa.sa_mask);
		sa.sa_flags   = 0;
		sa.sa_handler = SIG_DFL;
		sigaction(SIGCHLD, &sa, NULL);

		execvp(((char **) arg->v)[1], ((char **) arg->v) + 1);
		awm_error(
		    "execvp '%s' failed: %s", ((char **) arg->v)[1], strerror(errno));
		_exit(1);
	} else if (pid < 0) {
		awm_error("spawnscratch: fork: %s", strerror(errno));
	}
}
