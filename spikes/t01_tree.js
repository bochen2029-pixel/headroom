// spikes/t01_tree.js — the process tree that t01_jobs.exe puts in a job. Started only by it.
//
//   node t01_tree.js <role> <dir> <tag>
//
//   root        writes its record, spawns round 1 (tag r1), waits for <dir>/go2, spawns round 2
//               (tag r2), then idles. If <dir>/hold1 exists when it starts, round 1 also waits,
//               for <dir>/go1.
//   child       writes its record, spawns one grandchild with the same tag, idles
//   grandchild  writes its record, idles
//   detached    writes its record, idles (spawned with detached: true)
//
// A round is two children (each with one grandchild) and one detached child: five processes.
// Records are written to a temporary name and renamed, so the reader never sees half a file.
// Spawn errors are written as err-<pid>-<n>.json.
//
// Every process watches for <dir>/stop and exits by itself after 60 s whatever happens, so the
// tree cannot outlive the spike by more than a minute even if the spike dies.
'use strict';
const { spawn } = require('child_process');
const fs = require('fs');
const path = require('path');

const MAX_LIFE_MS = 60000;
const script = process.argv[1];
const [role, dir, tag] = process.argv.slice(2);
const started = Date.now();
let seq = 0;

function write(name, obj) {
  const tmp = path.join(dir, `tmp-${process.pid}-${seq++}`);
  fs.writeFileSync(tmp, JSON.stringify(obj));
  fs.renameSync(tmp, path.join(dir, name));
}

function fail(during, e) {
  write(`err-${process.pid}-${seq++}.json`, {
    pid: process.pid, role, during, error: String((e && e.message) || e),
  });
}

function launch(childRole, childTag, detached) {
  let p;
  try {
    p = spawn(process.execPath, [script, childRole, dir, childTag], {
      detached: !!detached,
      stdio: 'ignore',
      windowsHide: true,
    });
  } catch (e) {
    fail(childRole, e);
    return;
  }
  p.on('error', (e) => fail(childRole, e));
  if (detached) p.unref();
}

function round(r) {
  launch('child', r, false);
  launch('child', r, false);
  launch('detached', r, true);
}

write(`rec-${process.pid}.json`, { pid: process.pid, ppid: process.ppid, role, tag });

function rounds() {
  round('r1');
  const waiting = setInterval(() => {
    if (fs.existsSync(path.join(dir, 'go2'))) {
      clearInterval(waiting);
      round('r2');
    }
  }, 50);
}

if (role === 'root') {
  // With <dir>/hold1 present at start, round 1 waits for <dir>/go1: the spike tags the root first.
  if (fs.existsSync(path.join(dir, 'hold1'))) {
    const holding = setInterval(() => {
      if (fs.existsSync(path.join(dir, 'go1'))) {
        clearInterval(holding);
        rounds();
      }
    }, 50);
  } else {
    rounds();
  }
} else if (role === 'child') {
  launch('grandchild', tag, false);
}

setInterval(() => {
  if (fs.existsSync(path.join(dir, 'stop')) || Date.now() - started > MAX_LIFE_MS) process.exit(0);
}, 100);
