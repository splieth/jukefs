/*
 * jukehttpd - tiny web server for jukefs
 *
 * one process, fork() per connection, sendfile() for the mp3s. apache was
 * too big for us (and too boring).
 *
 * root is a symlink (/srv/juke/current) that jukefs-update.sh switches.
 * so resolve it again every time and never chdir() into it, or we never
 * see the new image.
 *
 *   /                  start page
 *   /music/<path>      dir listing or the file (with range)
 *   /m3u/<path>.m3u    playlist, one file or a whole dir
 *   /search?q=...      all words have to be in the path
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/sendfile.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define SERVER		"jukehttpd/1.0"
#define MAX_HITS	500
#define MAX_DEPTH	16

static const char *root = "/srv/juke/current";

/* the request. every connection is its own process, so globals */
static char method[8], uri[4096], host[256], range[128], client[64];
static int status;
static long long sent;
static FILE *out;

/* ---- small stuff ---- */

static void log_request(void)
{
	char date[64];
	time_t now = time(NULL);

	strftime(date, sizeof(date), "%d/%b/%Y:%H:%M:%S %z", localtime(&now));
	fprintf(stderr, "%s - - [%s] \"%s %s\" %d %lld\n",
		client, date, method, uri, status, sent);
}

static void http_date(char *buf, size_t len, time_t t)
{
	strftime(buf, len, "%a, %d %b %Y %H:%M:%S GMT", gmtime(&t));
}

/* status line + headers, the caller does the rest. TODO keep-alive */
static void header(int code, const char *reason, const char *type)
{
	char date[64];

	status = code;
	http_date(date, sizeof(date), time(NULL));
	fprintf(out, "HTTP/1.1 %d %s\r\nDate: %s\r\nServer: " SERVER "\r\n"
		"Connection: close\r\nContent-Type: %s\r\n",
		code, reason, date, type);
}

static void html_esc(const char *s)
{
	for (; *s; s++) {
		switch (*s) {
		case '<': fputs("&lt;", out); break;
		case '>': fputs("&gt;", out); break;
		case '&': fputs("&amp;", out); break;
		case '"': fputs("&quot;", out); break;
		default: fputc(*s, out);
		}
	}
}

/* everything except a-z 0-9 - _ . ~ / becomes %XX */
static void url_esc(const char *s)
{
	for (; *s; s++) {
		unsigned char c = *s;

		if (isalnum(c) || strchr("-_.~/", c))
			fputc(c, out);
		else
			fprintf(out, "%%%02X", c);
	}
}

static int hexval(int c)
{
	if (isdigit(c))
		return c - '0';
	c = tolower(c);
	return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* decode %XX (and '+'). no %00 */
static int url_decode(char *s, int plus)
{
	char *o = s;

	for (; *s; s++) {
		if (*s == '%') {
			int hi = hexval((unsigned char)s[1]);
			int lo = hi < 0 ? -1 : hexval((unsigned char)s[2]);

			if (lo < 0 || (hi == 0 && lo == 0))
				return -1;
			*o++ = hi << 4 | lo;
			s += 2;
		} else if (*s == '+' && plus) {
			*o++ = ' ';
		} else {
			*o++ = *s;
		}
	}
	*o = '\0';
	return 0;
}

/* no . or .., so nobody gets out of root */
static int path_ok(const char *rel)
{
	const char *p = rel;

	while (*p) {
		size_t n = strcspn(p, "/");

		if ((n == 1 && p[0] == '.') ||
		    (n == 2 && p[0] == '.' && p[1] == '.'))
			return 0;
		p += n;
		if (*p == '/')
			p++;
	}
	return 1;
}

static void full_path(char *buf, size_t len, const char *rel)
{
	snprintf(buf, len, "%s/%s", root, rel);
}

/* "Kraftwerk - Europa Endlos.mp3" -> "Kraftwerk - Europa Endlos" */
static void print_title(const char *name, int html)
{
	size_t n = strlen(name);
	char buf[NAME_MAX + 1];

	if (n > 4 && !strcasecmp(name + n - 4, ".mp3"))
		n -= 4;
	snprintf(buf, sizeof(buf), "%.*s", (int)n, name);
	if (html)
		html_esc(buf);
	else
		fputs(buf, out);
}

/* ---- html ---- */

/* ---- request ---- */

static void read_request(int fd)
{
	static char buf[8192];
	size_t len = 0;
	char *line, *next, *end = NULL;
	ssize_t n;

	while (len < sizeof(buf) - 1) {
		n = read(fd, buf + len, sizeof(buf) - 1 - len);
		if (n <= 0)
			exit(0);
		len += n;
		buf[len] = '\0';
		end = strstr(buf, "\r\n\r\n");
		if (!end)
			end = strstr(buf, "\n\n");
		if (end)
			break;
	}
	if (!end) {
		error_page(400, "Bad Request");
		return;
	}
	*end = '\0';

	for (line = buf; line; line = next) {
		next = strchr(line, '\n');
		if (next)
			*next++ = '\0';
		line[strcspn(line, "\r")] = '\0';
		if (line == buf) {
			if (sscanf(line, "%7s %4095s", method, uri) != 2)
				method[0] = '\0';
		} else if (!strncasecmp(line, "Host:", 5)) {
			snprintf(host, sizeof(host), "%s",
				 line + 5 + strspn(line + 5, " \t"));
		} else if (!strncasecmp(line, "Range:", 6)) {
			snprintf(range, sizeof(range), "%s",
				 line + 6 + strspn(line + 6, " \t"));
		}
	}
}

static void handle(int fd, const struct sockaddr_in *peer)
{
	static char empty[1];
	char path[4096], *query;
	size_t n;
	struct sockaddr_in me;
	socklen_t len = sizeof(me);

	snprintf(client, sizeof(client), "%s", inet_ntoa(peer->sin_addr));
	out = fdopen(fd, "w");
	if (!out)
		exit(1);
	alarm(30);
	read_request(fd);
	if (status)
		goto done;
	alarm(120);

	/* only harmless host names go into the playlist */
	if (!host[0] || strspn(host, "abcdefghijklmnopqrstuvwxyz"
			      "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-:[]") !=
	    strlen(host)) {
		getsockname(fd, (struct sockaddr *)&me, &len);
		snprintf(host, sizeof(host), "%s:%d", inet_ntoa(me.sin_addr),
			 ntohs(me.sin_port));
	}

	if (strcmp(method, "GET") && strcmp(method, "HEAD")) {
		error_page(501, "Not Implemented");
		goto done;
	}
	snprintf(path, sizeof(path), "%s", uri);
	query = strchr(path, '?');
	if (query)
		*query++ = '\0';
	if (path[0] != '/' || url_decode(path, 0) < 0 || !path_ok(path)) {
		error_page(400, "Bad Request");
		goto done;
	}
	for (n = strlen(path); n > 1 && path[n - 1] == '/'; n--)
		path[n - 1] = '\0';

	if (!strcmp(path, "/"))
		page_index();
	else if (!strncmp(path, "/music/", 7))
		serve_music(path + 7);
	else if (!strcmp(path, "/music"))
		serve_music("");
	else
		error_page(404, "Not Found");
done:
	fflush(out);
	log_request();
	fclose(out);
}

static void usage(void)
{
	fprintf(stderr, "usage: jukehttpd [-p port] [-a address] [-r root] [-d]\n"
		"  -p  port (default 8000)\n"
		"  -a  listen address (default all)\n"
		"  -r  music root (default /srv/juke/current)\n"
		"  -d  run in the background\n");
	exit(2);
}

int main(int argc, char **argv)
{
	struct sockaddr_in addr;
	int sock, c, daemonize = 0, one = 1;

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(8000);
	addr.sin_addr.s_addr = htonl(INADDR_ANY);

	while ((c = getopt(argc, argv, "p:a:r:dh")) != -1) {
		switch (c) {
		case 'p':
			addr.sin_port = htons(atoi(optarg));
			break;
		case 'a':
			if (!inet_aton(optarg, &addr.sin_addr))
				usage();
			break;
		case 'r':
			root = optarg;
			break;
		case 'd':
			daemonize = 1;
			break;
		default:
			usage();
		}
	}

	sock = socket(AF_INET, SOCK_STREAM, 0);
	if (sock < 0 ||
	    setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0 ||
	    bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
	    listen(sock, 64) < 0) {
		perror("jukehttpd");
		return 1;
	}
	if (daemonize && daemon(0, 1) < 0) {
		perror("jukehttpd: daemon");
		return 1;
	}
	signal(SIGCHLD, SIG_IGN);	/* no zombies. wtf, that's really all it takes? */
	signal(SIGPIPE, SIG_IGN);
	fprintf(stderr, "jukehttpd: serving %s on port %d\n",
		root, ntohs(addr.sin_port));

	for (;;) {
		struct sockaddr_in peer;
		socklen_t len = sizeof(peer);
		int fd = accept(sock, (struct sockaddr *)&peer, &len);

		if (fd < 0)
			continue;
		switch (fork()) {
		case 0:
			close(sock);
			handle(fd, &peer);
			_exit(0);
		case -1:
			perror("jukehttpd: fork");
			break;
		}
		close(fd);
	}
}
