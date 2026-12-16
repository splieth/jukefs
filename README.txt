jukefs - the dorm jukebox
=========================

all the music on one box, sorted by artist, genre and year, playable from every room. if something's broken, go bug christian.


listening
---------

open http://<server>:8000/ in your browser (christian knows the address).

- browse by artist, genre, year, or "all" for everything in one list
- click a title and winamp or vlc plays it (you get a tiny .m3u)
- "play all" on a dir is a playlist for the whole album / artist / genre
- "download" if you want the actual file
- the search box wants words. everything that has all of them somewhere in artist, album, title, genre or year shows up, so "kraftwerk 1977" works. upper/lowercase doesn't matter, umlauts too.

clicking a title does nothing / shows garbage? your browser doesn't know what to do with .m3u files. in the dialog say "open with" winamp or vlc and tick "do this automatically".

vlc can usually jump around in a song, the server supports that.


getting your music on there
---------------------------

bring christian your mp3s (usb stick, dvd, whatever; obviously legally acquired). every night at 3:30 the box builds everything new and switches over. if you're listening right then, your song keeps playing, promise.

the jukebox sorts ONLY by the id3 tags, not by folders or file names. so tag your stuff (mp3tag on windows, easytag on linux):

- no artist tag   -> Unknown Artist   (same for album, genre, year)
- no title tag    -> the file name is the title
- track number    -> "01 - Title.mp3", so albums are in order
- id3v1, v2.3 and v2.4 work. v2.2 (really old itunes rips) doesn't, those end up with only the v1 tag or the file name

"/" in a tag becomes "-" (AC/DC -> AC-DC). two songs with the same name on one album become "Song.mp3" and "Song (2).mp3".

only .mp3. no ogg, no wma, no m4a.

nobody can delete or change anything through the jukebox, the whole thing is read-only.


for the nerds
-------------

it's a filesystem. kernel module for linux 2.6.20, the music shows up like this:

  /all/Kraftwerk - Europa Endlos.mp3
  /artist/Kraftwerk/Trans Europa Express/01 - Europa Endlos.mp3
  /genre/Electronic/Kraftwerk/Trans Europa Express/01 - Europa Endlos.mp3
  /year/1977/Kraftwerk/Trans Europa Express/01 - Europa Endlos.mp3

all four are the same file (same inode). the web server is just a frontend for these dirs, the search just searches the paths (they contain all the tags anyway).

  kernel/      jukefs.ko
  include/     jukefs_fs.h, the on-disk format (TODO document it properly)
  mkfs/        mkfs.jukefs + the id3 parser
  httpd/       jukehttpd
  scripts/     jukefs-update.sh, for cron
  tests/       fake mp3s + the test script

how it works:

  /srv/music  --mkfs.jukefs-->  images/juke-<time>.img
              --mount -o loop-> mnt/juke-<time>/{all,artist,genre,year}
  current -> mnt/juke-<time>    <- jukehttpd reads through this link

- mkfs.jukefs does all the hard stuff (tags, charsets, cleaning names, dupes, sorting) and writes an image, like cramfs. the kernel never writes anything, that's why the module is about as small as romfs.
- dirs aren't stored anywhere. every view is a sorted list of track ids and a dir is the piece of it where the first keys are equal. the inode number encodes view, level and start, so read_inode computes it all.
- files are stored in one piece, get_block is start + iblock. reading goes through the page cache, so sendfile works for free.
- on mount the metadata goes into ram (2-3 MB for 20000 tracks) and gets checked once. after that, no more checks.
- the nightly update builds a new image next to the old one, mounts it and switches the "current" link with ln -sfn + mv -T (rename is atomic). the old one gets umount -l, running streams keep reading from it. 2.6.20 doesn't free loop devices by itself, so the script retries losetup -d every run until nobody uses the old image anymore.
- jukehttpd resolves the link on every request, so no restart needed. fork() per connection, blocking sendfile().

running your own:

  make && sudo make install && sudo modprobe jukefs
  sudo mkdir -p /srv/juke
  sudo MUSIC=/srv/music BASE=/srv/juke jukefs-update.sh
  sudo -u nobody jukehttpd -d -p 8000 -r /srv/juke/current 2>>/var/log/jukehttpd.log

other kernel tree: make KDIR=/usr/src/linux-2.6.20. just an image to play with: mkfs.jukefs -v /srv/music music.img (-v prints all the tags), then mount -t jukefs -o loop,ro music.img /mnt/juke.

the cron job, with MUSIC and BASE in /etc/default/jukefs:

  30 3 * * *  root  /usr/local/sbin/jukefs-update.sh >>/var/log/jukefs.log 2>&1

it only rebuilds if something under $MUSIC changed (-f forces it). after a reboot, in /etc/rc.local before "exit 0":

  modprobe jukefs
  /usr/local/sbin/jukefs-update.sh mount
  sudo -u nobody /usr/local/sbin/jukehttpd -d -r /srv/juke/current 2>>/var/log/jukehttpd.log

tests (needs root): sudo tests/run-tests.sh kernel/jukefs.ko

known stuff / TODO:

- max 2^25 tracks, 16 views, 4 GB per file
- no id3v2.2, compressed or encrypted id3 frames get skipped
- jukehttpd: no keep-alive, only one range per request
- TODO write the on-disk format down properly


2026
====
Found this when retiring my private gitosis server from <it's been a while>. Thought this might be worth saving :D
I might add something to test this at a later point in time (probably won't)...
