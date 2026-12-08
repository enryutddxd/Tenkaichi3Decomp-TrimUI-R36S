-- Dragon Net Battle's rooms (port/r36s/server/worker.js): run once in the D1 database's console
CREATE TABLE IF NOT EXISTS rooms (code TEXT PRIMARY KEY, name TEXT, pub INTEGER, addr TEXT, laddr TEXT, raddr TEXT DEFAULT '', ver INTEGER, updated INTEGER);
CREATE TABLE IF NOT EXISTS probes (id INTEGER PRIMARY KEY AUTOINCREMENT, code TEXT, name TEXT, addr TEXT, laddr TEXT, t INTEGER);
CREATE INDEX IF NOT EXISTS probes_code ON probes (code, id);
-- the online ranking (worker.js makes these itself too)
CREATE TABLE IF NOT EXISTS players (name TEXT PRIMARY KEY COLLATE NOCASE, token TEXT, fav TEXT DEFAULT '', wins INTEGER DEFAULT 0, losses INTEGER DEFAULT 0, fwins INTEGER DEFAULT 0, created INTEGER, seen INTEGER);
CREATE TABLE IF NOT EXISTS matches (key TEXT PRIMARY KEY, p0 TEXT DEFAULT '', p1 TEXT DEFAULT '', beat0 INTEGER DEFAULT 0, beat1 INTEGER DEFAULT 0, rep0 TEXT DEFAULT '', rep1 TEXT DEFAULT '', created INTEGER, settled INTEGER DEFAULT 0);
