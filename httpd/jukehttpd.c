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

static void page_head(const char *title)
{
	header(200, "OK", "text/html; charset=utf-8");
	fputs("\r\n", out);
	if (!strcmp(method, "HEAD"))
		return;
	fputs("<!DOCTYPE HTML PUBLIC \"-//W3C//DTD HTML 4.01 Transitional//EN\">\n"
	      "<html><head><meta http-equiv=\"Content-Type\" "
	      "content=\"text/html; charset=utf-8\">\n<title>", out);
	html_esc(title);
	fputs(" - jukefs</title>\n<style type=\"text/css\">\n"
	      "body { font: 12px Verdana, Arial, sans-serif; background: #e8ecf2;"
	      " margin: 0; }\n"
	      "#head { background: #2b4c7e; color: #fff; padding: 8px 16px;"
	      " border-bottom: 3px solid #f90; }\n"
	      "#head a { color: #fff; font-weight: bold; font-size: 16px; }\n"
	      "#head form { float: right; margin: 0; }\n"
	      "#main { background: #fff; border: 1px solid #b0b8c8;"
	      " margin: 16px; padding: 8px 16px 16px; }\n"
	      "h1 { font-size: 15px; color: #2b4c7e; }\n"
	      "a { color: #1a50b0; text-decoration: none; }\n"
	      "a:hover { text-decoration: underline; }\n"
	      "table { border-collapse: collapse; width: 100%; }\n"
	      "td { padding: 3px 6px; border-bottom: 1px solid #e4e4e4; }\n"
	      "td.act { width: 10em; text-align: right; font-size: 10px; }\n"
	      ".dim { color: #889; font-size: 10px; }\n"
	      "</style></head>\n<body>\n<div id=\"head\">"
	      "<form action=\"/search\" method=\"get\">"
	      "<input type=\"text\" name=\"q\" size=\"30\"> "
	      "<input type=\"submit\" value=\"Search\"></form>"
	      "<a href=\"/\">&#9835; jukefs</a></div>\n<div id=\"main\">\n", out);
}

static void page_tail(void)
{
	fprintf(out, "</div>\n<p class=\"dim\" style=\"margin: 0 16px\">"
		SERVER "</p>\n</body></html>\n");
}

static void error_page(int code, const char *reason)
{
	header(code, reason, "text/html");
	fputs("\r\n", out);
	if (strcmp(method, "HEAD"))
		fprintf(out, "<html><body><h1>%d %s</h1></body></html>\n",
			code, reason);
}

/* m3u for winamp/vlc, or download */
static void track_links(const char *rel)
{
	fputs("<a href=\"/m3u/", out);
	url_esc(rel);
	fputs(".m3u\">m3u</a> | <a href=\"/music/", out);
	url_esc(rel);
	fputs("\">download</a>", out);
}

/* Home / artist / Kraftwerk /, every piece is a link */
static void breadcrumbs(const char *rel)
{
	const char *p = rel;

	fputs("<h1><a href=\"/music/\">Home</a> / ", out);
	while (*p) {
		size_t n = strcspn(p, "/");
		char part[NAME_MAX + 1], prefix[PATH_MAX];

		snprintf(part, sizeof(part), "%.*s", (int)n, p);
		snprintf(prefix, sizeof(prefix), "%.*s", (int)(p - rel + n), rel);
		fputs("<a href=\"/music/", out);
		url_esc(prefix);
		fputs("/\">", out);
		html_esc(part);
		fputs("</a> / ", out);
		p += n;
		if (*p == '/')
			p++;
	}
	fputs("</h1>\n", out);
}

struct entry {
	char	*name;
	int	dir;
};

static int cmp_entry(const void *a, const void *b)
{
	const struct entry *x = a, *y = b;

	if (x->dir != y->dir)
		return y->dir - x->dir;
	return strcmp(x->name, y->name);
}

/* read a dir, -1 if it's not there */
static int read_dir(const char *rel, struct entry **list)
{
	char full[PATH_MAX], path[PATH_MAX];
	struct dirent *d;
	struct stat st;
	int n = 0, alloc = 0;
	DIR *dir;

	full_path(full, sizeof(full), rel);
	dir = opendir(full);
	if (!dir)
		return -1;
	*list = NULL;
	while ((d = readdir(dir))) {
		int isdir;

		if (d->d_name[0] == '.')
			continue;
		if (d->d_type == DT_DIR || d->d_type == DT_REG) {
			isdir = d->d_type == DT_DIR;
		} else {
			snprintf(path, sizeof(path), "%s/%s", full, d->d_name);
			if (stat(path, &st) < 0)
				continue;
			isdir = S_ISDIR(st.st_mode);
		}
		if (n == alloc) {
			alloc = alloc ? 2 * alloc : 64;
			*list = realloc(*list, alloc * sizeof(**list));
			if (!*list)
				exit(1);
		}
		(*list)[n].name = strdup(d->d_name);
		(*list)[n].dir = isdir;
		n++;
	}
	closedir(dir);
	qsort(*list, n, sizeof(**list), cmp_entry);
	return n;
}

/* recursive and sorted, fn for every file. fn != 0 -> stop */
typedef int (*walk_fn)(const char *rel, const char *name, void *arg);

static int walk(const char *rel, walk_fn fn, void *arg, int depth)
{
	struct entry *list;
	char sub[PATH_MAX];
	int i, n, stop = 0;

	n = read_dir(rel, &list);
	if (n < 0 || depth > MAX_DEPTH)
		return 0;
	for (i = 0; i < n; i++) {
		snprintf(sub, sizeof(sub), "%s%s%s", rel, *rel ? "/" : "",
			 list[i].name);
		if (!stop)
			stop = list[i].dir ? walk(sub, fn, arg, depth + 1) :
					     fn(sub, list[i].name, arg);
		free(list[i].name);
	}
	free(list);
	return stop;
}

static void page_index(void)
{
	char image[PATH_MAX];
	struct entry *list, *all;
	int i, n, ntracks;
	ssize_t len;

	n = read_dir("", &list);
	ntracks = read_dir("all", &all);
	for (i = 0; i < ntracks; i++)
		free(all[i].name);
	if (ntracks >= 0)
		free(all);
	page_head("Home");
	if (!strcmp(method, "HEAD"))
		return;
	fputs("<h1>Browse</h1>\n<table>\n", out);
	for (i = 0; i < n; i++) {
		fputs("<tr><td><a href=\"/music/", out);
		url_esc(list[i].name);
		fputs("/\">", out);
		html_esc(list[i].name);
		fputs("</a></td></tr>\n", out);
		free(list[i].name);
	}
	if (n >= 0)
		free(list);
	fputs("</table>\n<p class=\"dim\">", out);
	if (ntracks >= 0)
		fprintf(out, "%d tracks. ", ntracks);

	/* which image is live right now. handy for debugging the update */
	len = readlink(root, image, sizeof(image) - 1);
	if (len > 0) {
		image[len] = '\0';
		fputs("Image: ", out);
		html_esc(strrchr(image, '/') ? strrchr(image, '/') + 1 : image);
	}
	fputs("</p>\n", out);
	page_tail();
}

static void page_dir(const char *rel)
{
	struct entry *list;
	char sub[PATH_MAX];
	int i, n;

	n = read_dir(rel, &list);
	if (n < 0) {
		error_page(404, "Not Found");
		return;
	}
	page_head(*rel ? rel : "Music");
	if (!strcmp(method, "HEAD"))
		return;
	breadcrumbs(rel);
	if (*rel) {
		fputs("<p>Play all: <a href=\"/m3u/", out);
		url_esc(rel);
		fputs(".m3u\">m3u playlist</a></p>\n", out);
	}
	fputs("<table>\n", out);
	for (i = 0; i < n; i++) {
		snprintf(sub, sizeof(sub), "%s%s%s", rel, *rel ? "/" : "",
			 list[i].name);
		fputs("<tr><td>", out);
		if (list[i].dir) {
			fputs("<a href=\"", out);
			url_esc(list[i].name);
			fputs("/\">", out);
			html_esc(list[i].name);
			fputs("/</a></td><td class=\"act\">", out);
		} else {
			fputs("<a href=\"/m3u/", out);
			url_esc(sub);
			fputs(".m3u\">", out);
			print_title(list[i].name, 1);
			fputs("</a></td><td class=\"act\">", out);
			track_links(sub);
		}
		fputs("</td></tr>\n", out);
		free(list[i].name);
	}
	fputs("</table>\n", out);
	free(list);
	page_tail();
}

/* whole file or one range. TODO multiple ranges */
static void send_file(int fd, const struct stat *st)
{
	long long start = 0, end = st->st_size - 1, size = st->st_size;
	char date[64];
	off_t off;

	if (range[0]) {
		long long a = -1, b = -1;
		char *p = range + 6, *e;

		if (strncmp(range, "bytes=", 6) || strchr(range, ','))
			goto full;		/* can't do that, whole file */
		if (isdigit((unsigned char)*p)) {
			a = strtoll(p, &e, 10);
			p = e;
		}
		if (*p++ != '-')
			goto full;
		if (isdigit((unsigned char)*p)) {
			b = strtoll(p, &e, 10);
			p = e;
		}
		if (*p || (a < 0 && b < 0))
			goto full;
		if (a < 0) {			/* "-n": the last n bytes */
			start = b < size ? size - b : 0;
		} else {
			start = a;
			if (b >= 0 && b < end)
				end = b;
		}
		if (start >= size || start > end) {
			header(416, "Requested Range Not Satisfiable",
			       "text/plain");
			fprintf(out, "Content-Range: bytes */%lld\r\n"
				"Content-Length: 0\r\n\r\n", size);
			return;
		}
		header(206, "Partial Content", "audio/mpeg");
		fprintf(out, "Content-Range: bytes %lld-%lld/%lld\r\n",
			start, end, size);
		goto headers;
	}
full:
	start = 0;
	end = size - 1;
	header(200, "OK", "audio/mpeg");
headers:
	http_date(date, sizeof(date), st->st_mtime);
	fprintf(out, "Accept-Ranges: bytes\r\nLast-Modified: %s\r\n"
		"Content-Length: %lld\r\n\r\n", date, end - start + 1);
	fflush(out);	/* or the headers come AFTER the mp3. took an hour to find */
	if (!strcmp(method, "HEAD"))
		return;

	off = start;
	while (off <= end) {
		size_t chunk = end - off + 1 > (1 << 20) ? 1 << 20 :
			       end - off + 1;
		ssize_t n;

		alarm(60);		/* if you hang, you're out */
		n = sendfile(fileno(out), fd, &off, chunk);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		sent += n;
	}
}

static void serve_music(const char *rel)
{
	char full[PATH_MAX];
	struct stat st;
	int fd;

	full_path(full, sizeof(full), rel);
	if (stat(full, &st) < 0) {
		error_page(errno == ENOENT ? 404 : 403,
			   errno == ENOENT ? "Not Found" : "Forbidden");
		return;
	}
	if (S_ISDIR(st.st_mode)) {
		size_t n = strlen(uri);

		if (n == 0 || uri[n - 1] != '/') {	/* or relative links break */
			header(301, "Moved Permanently", "text/html");
			fprintf(out, "Location: %s/\r\n\r\n", uri);
			return;
		}
		page_dir(rel);
		return;
	}
	fd = open(full, O_RDONLY);
	if (fd < 0 || fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
		error_page(403, "Forbidden");
		return;
	}
	send_file(fd, &st);
	close(fd);
}

static int m3u_entry(const char *rel, const char *name, void *arg)
{
	fputs("#EXTINF:-1,", out);
	print_title(name, 0);
	fprintf(out, "\r\nhttp://%s/music/", host);
	url_esc(rel);
	fputs("\r\n", out);
	return 0;
}

/* playlist for one file or everything below a dir */
static void serve_m3u(char *rel)
{
	char full[PATH_MAX];
	size_t n = strlen(rel);
	struct stat st;

	if (n > 4 && !strcmp(rel + n - 4, ".m3u"))
		rel[n - 4] = '\0';
	full_path(full, sizeof(full), rel);
	if (stat(full, &st) < 0) {
		error_page(404, "Not Found");
		return;
	}
	header(200, "OK", "audio/x-mpegurl");
	fputs("\r\n", out);
	if (!strcmp(method, "HEAD"))
		return;
	fputs("#EXTM3U\r\n", out);
	if (S_ISDIR(st.st_mode))
		walk(rel, m3u_entry, NULL, 0);
	else
		m3u_entry(rel, strrchr(rel, '/') ? strrchr(rel, '/') + 1 : rel,
			  NULL);
}

/*
 * search: the paths already contain all the tags, so we just search the
 * paths. "electronic 1977" finds genre/ and year/ alike. a track has many
 * paths but only one inode -> show it once.
 * ms: best hack in the whole project. cd: no, get_block.
 */

struct search {
	char	**words;
	int	nwords;
	ino_t	*seen;		/* hash set, open addressing */
	size_t	seen_size;
	size_t	nseen;
	int	hits;
};

static int seen_add(struct search *s, ino_t ino)
{
	size_t i;

	if (2 * (s->nseen + 1) > s->seen_size) {
		ino_t *old = s->seen;
		size_t j, n = s->seen_size;

		s->seen_size = n ? 2 * n : 1024;
		s->seen = calloc(s->seen_size, sizeof(ino_t));
		if (!s->seen)
			exit(1);
		s->nseen = 0;
		for (j = 0; j < n; j++)
			if (old[j])
				seen_add(s, old[j]);
		free(old);
	}
	for (i = ino % s->seen_size; s->seen[i]; i = (i + 1) % s->seen_size)
		if (s->seen[i] == ino)
			return 0;
	s->seen[i] = ino;
	s->nseen++;
	return 1;
}

/* ascii + latin-1 in utf-8 (ae oe ue ...), or nobody finds die aerzte */
static char *lower(const char *s)
{
	unsigned char *l = (unsigned char *)strdup(s), *p;

	if (!l)
		exit(1);
	for (p = l; *p; p++) {
		*p = tolower(*p);
		if (p[0] == 0xc3 && p[1] >= 0x80 && p[1] <= 0x9e && p[1] != 0x97)
			*++p += 0x20;
	}
	return (char *)l;
}

static int search_entry(const char *rel, const char *name, void *arg)
{
	struct search *s = arg;
	char full[PATH_MAX], *l = lower(rel);
	struct stat st;
	int i, match = 1;

	for (i = 0; i < s->nwords && match; i++)
		match = strstr(l, s->words[i]) != NULL;
	free(l);
	full_path(full, sizeof(full), rel);
	if (!match || stat(full, &st) < 0 || !seen_add(s, st.st_ino))
		return 0;

	fputs("<tr><td><a href=\"/m3u/", out);
	url_esc(rel);
	fputs(".m3u\">", out);
	print_title(name, 1);
	fputs("</a><br><span class=\"dim\">", out);
	html_esc(rel);
	fputs("</span></td><td class=\"act\">", out);
	track_links(rel);
	fputs("</td></tr>\n", out);
	return ++s->hits >= MAX_HITS;
}

static void page_search(char *query)
{
	struct search s;
	char *q = NULL, *p, *tok;
	struct entry *top;
	int i, n, stop = 0;

	for (p = strtok(query, "&"); p; p = strtok(NULL, "&"))
		if (!strncmp(p, "q=", 2) && url_decode(p + 2, 1) == 0)
			q = p + 2;
	memset(&s, 0, sizeof(s));
	page_head("Search");
	if (!strcmp(method, "HEAD"))
		return;
	fputs("<h1>Search: ", out);
	html_esc(q ? q : "");
	fputs("</h1>\n<table>\n", out);

	s.words = calloc(q ? strlen(q) / 2 + 1 : 1, sizeof(char *));
	for (tok = q ? strtok(q, " \t") : NULL; tok; tok = strtok(NULL, " \t"))
		s.words[s.nwords++] = lower(tok);

	/* artist first, those paths read nicest */
	n = s.nwords ? read_dir("", &top) : 0;
	for (i = 0; i < n && !stop; i++)
		if (top[i].dir && !strcmp(top[i].name, "artist"))
			stop = walk(top[i].name, search_entry, &s, 1);
	for (i = 0; i < n && !stop; i++)
		if (top[i].dir && strcmp(top[i].name, "artist"))
			stop = walk(top[i].name, search_entry, &s, 1);
	for (i = 0; i < n; i++)
		free(top[i].name);
	if (n > 0)
		free(top);

	fputs("</table>\n<p class=\"dim\">", out);
	if (s.hits >= MAX_HITS)
		fprintf(out, "Only the first %d hits are shown.", MAX_HITS);
	else
		fprintf(out, "%d track%s found.", s.hits,
			s.hits == 1 ? "" : "s");
	fputs("</p>\n", out);
	page_tail();
}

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
	else if (!strcmp(path, "/search"))
		page_search(query ? query : empty);
	else if (!strncmp(path, "/music/", 7))
		serve_music(path + 7);
	else if (!strncmp(path, "/m3u/", 5))
		serve_m3u(path + 5);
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
