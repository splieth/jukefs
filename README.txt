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


