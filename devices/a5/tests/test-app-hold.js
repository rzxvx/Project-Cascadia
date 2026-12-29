// SPDX-License-Identifier: GPL-2.0-only
// Run with node --test devices/a5/tests/test-app-hold.js. No iOS bridge.
'use strict';
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const test = require('node:test');
const vm = require('node:vm');

const html = fs.readFileSync(path.join(__dirname, '../app/www/index.html'), 'utf8');
const page = new vm.Script(html.split('<script>')[1].split('</script>')[0]);
const status = {
  model: 'iPad2,5', build: '12H321', root: 1, manifest: 1, volumeMiB: 2048,
  release: 'v1', files: [{path: '/kernelcache', have: 'current', ok: 1}]
};
const finger = (identifier = 0, x = 0, y = 0) =>
  ({identifier, clientX: 384 + x, clientY: 240 + y});

function screen(noticeOff = true) {
  const commands = [], frames = [], nodes = {};
  let now = 0;
  function element() {
    const listeners = {};
    return {
      hidden: true, style: {},
      addEventListener(type, fn) { (listeners[type] ||= []).push(fn); },
      emit(type, e) { for (const fn of listeners[type] || []) fn(e); },
      appendChild() {},
      setAttribute(name, value) { this[name] = value; }
    };
  }
  const get = id => (nodes[id] ||= element());
  const document = Object.assign(element(), {
    getElementById: get, createElement: element, createTextNode: text => text,
    documentElement: {
      appendChild(frame) { commands.push(frame.src); },
      removeChild() {}
    }
  });
  const window = Object.assign(element(), {
    webkitRequestAnimationFrame(fn) { frames.push(fn); }
  });
  const button = get('boot');
  get('glow').opacity = '0';
  button.getBoundingClientRect = () =>
    ({left: 252, right: 516, top: 108, bottom: 372, width: 264, height: 264});
  page.runInNewContext({
    window, document, Date: {now: () => now}, confirm: () => true,
    localStorage: {getItem: () => noticeOff ? 'off' : null}
  }, {timeout: 1000, contextCodeGeneration: {strings: false, wasm: false}});
  window.cascadiaStatus(status, 0.8);

  function touch(type, touches, target = button) {
    const e = {touches, preventDefault() {}};
    document.emit(type, e);
    target.emit(type, e);
  }
  function advance(ms) {
    now += ms;
    for (const frame of frames.splice(0)) frame(now);
  }
  function cancelled() {
    advance(2000);
    assert.equal(commands.includes('cascadia:boot'), false);
    assert.equal(get('ask').hidden, true);
    assert.equal(get('glow').opacity, '0');
  }
  return {touch, advance, cancelled, commands, window, get, frames};
}

test('one uninterrupted hold starts once, never before 1200 ms', () => {
  const s = screen();
  s.touch('touchstart', [finger()]);
  s.advance(1199);
  s.touch('touchmove', [finger(0, 10, -10)]);
  assert.deepEqual(s.commands, ['cascadia:latest:stable']);
  s.advance(1);
  s.advance(1500);
  assert.deepEqual(s.commands, ['cascadia:latest:stable', 'cascadia:boot']);
});

for (const type of ['touchend', 'touchcancel']) {
  test(type + ' cancels and a new press needs the full interval', () => {
    const s = screen();
    s.touch('touchstart', [finger()]);
    s.advance(1100);
    s.touch(type, []);
    s.touch('touchstart', [finger(1)]);
    s.advance(100);
    assert.deepEqual(s.commands, ['cascadia:latest:stable']);
    assert.equal(s.frames.length, 1);
    s.advance(1100);
    assert.deepEqual(s.commands, ['cascadia:latest:stable', 'cascadia:boot']);
  });
}

for (const [x, y] of [[140, 0], [-100, 100]]) {
  test('sliding off the circle cancels even after returning ' + [x, y], () => {
    const s = screen();
    s.touch('touchstart', [finger()]);
    s.advance(1100);
    s.touch('touchmove', [finger(0, x, y)]);
    s.touch('touchmove', [finger()]);
    s.cancelled();
  });
}

test('a second finger elsewhere cancels the hold', () => {
  const s = screen();
  s.touch('touchstart', [finger()]);
  s.advance(900);
  s.touch('touchstart', [finger(), finger(1, 200)], s.get('checks'));
  s.cancelled();
});

test('a two-finger start is ignored', () => {
  const s = screen();
  s.touch('touchstart', [finger(), finger(1)]);
  s.cancelled();
});

test('a different contact cannot finish a hold', () => {
  const s = screen();
  s.touch('touchstart', [finger()]);
  s.touch('touchmove', [finger(1)]);
  s.cancelled();
});

for (const type of ['pagehide', 'resize']) {
  test(type + ' cancels a hold', () => {
    const s = screen();
    s.touch('touchstart', [finger()]);
    s.advance(1199);
    s.window.emit(type);
    s.cancelled();
  });
}

test('iOS interruption cancels before the next frame, then a fresh hold works', () => {
  const s = screen();
  s.touch('touchstart', [finger()]);
  s.advance(1199);
  s.window.cascadiaCancelHold();
  assert.equal(s.get('glow').opacity, '0');
  s.cancelled();
  s.touch('touchstart', [finger()]);
  s.advance(1200);
  assert.deepEqual(s.commands, ['cascadia:latest:stable', 'cascadia:boot']);
});

test('a blocked status arriving mid-hold stops the gesture', () => {
  const s = screen();
  s.touch('touchstart', [finger()]);
  s.advance(600);
  s.window.cascadiaStatus({...status, manifest: 0}, 0.8);
  s.cancelled();
  assert.equal(s.get('boot').disabled, true);
});

test('a late release notification still requires confirmation', () => {
  const s = screen();
  s.touch('touchstart', [finger()]);
  s.advance(600);
  s.window.cascadiaLatest({ok: true, latest: 'v2'});
  s.advance(600);
  assert.equal(s.get('ask').hidden, false);
  assert.match(s.get('ask-text').textContent, /v2/);
  s.get('ask-no').emit('click');
  s.cancelled();
});

test('a battery warning during the hold still requires confirmation', () => {
  const s = screen();
  s.touch('touchstart', [finger()]);
  s.advance(600);
  s.window.cascadiaStatus(status, 0.05);
  s.advance(600);
  assert.equal(s.get('ask').hidden, false);
  assert.match(s.get('ask-text').textContent, /5%/);
  assert.deepEqual(s.commands, ['cascadia:latest:stable']);
});

test('an update interrupts the hold even if it ends before the next frame', () => {
  const s = screen();
  s.window.cascadiaLatest({ok: true, latest: 'v2'});
  s.touch('touchstart', [finger()]);
  s.advance(1000);
  s.get('update').emit('click');
  s.window.cascadiaRunEnd(0);
  s.window.cascadiaStatus({...status, release: 'v2'}, 0.8);
  s.cancelled();
  assert.deepEqual(s.commands, ['cascadia:latest:stable', 'cascadia:update', 'cascadia:status']);
});

test('the screen notice still waits for explicit confirmation', () => {
  const s = screen(false);
  s.touch('touchstart', [finger()]);
  s.advance(1200);
  assert.deepEqual(s.commands, ['cascadia:latest:stable']);
  assert.equal(s.get('ask-dark').hidden, false);
  s.get('ask-yes').emit('click');
  assert.deepEqual(s.commands, ['cascadia:latest:stable', 'cascadia:boot']);
});

function openNotice() {
  const s = screen(false);
  s.touch('touchstart', [finger()]);
  s.advance(1200);
  assert.equal(s.get('ask').hidden, false);
  return s;
}

for (const failure of [null, {...status, manifest: 0}]) {
  test((failure ? 'failed check' : 'missing helper') + ' invalidates a pending Start', () => {
    const s = openNotice();
    s.window.cascadiaStatus(failure, 0.8);
    s.get('ask-yes').emit('click'); // A tap queued before the change.
    s.cancelled();
    assert.equal(s.get('boot').disabled, true);
    s.window.cascadiaStatus(status, 0.8);
    s.cancelled();
    assert.equal(s.get('boot').disabled, false);
  });
}

test('new warnings after the hold require a fresh confirmation', () => {
  const s = openNotice();
  s.window.cascadiaLatest({ok: true, latest: 'v2'});
  s.get('ask-yes').emit('click');
  s.cancelled();
  s.touch('touchstart', [finger()]);
  s.advance(1200);
  assert.match(s.get('ask-text').textContent, /v2/);
  s.window.cascadiaStatus(status, 0.05);
  s.get('ask-yes').emit('click');
  s.cancelled();
  s.touch('touchstart', [finger()]);
  s.advance(1200);
  assert.match(s.get('ask-text').textContent, /5%.*v2/);
  s.get('ask-yes').emit('click');
  assert.deepEqual(s.commands, ['cascadia:latest:stable', 'cascadia:boot']);
});

test('a routine refresh keeps the prompt and a double tap starts only once', () => {
  const s = openNotice();
  s.window.cascadiaLatest({ok: true, latest: 'v1'});
  s.window.cascadiaStatus(status, 0.75);
  assert.equal(s.get('ask').hidden, false);
  s.get('ask-yes').emit('click');
  s.get('ask-yes').emit('click');
  assert.deepEqual(s.commands, ['cascadia:latest:stable', 'cascadia:boot']);
});

test('confirmation blocks other actions until canceled', () => {
  const s = screen();
  s.window.cascadiaStatus({...status, rollback: 1}, 0.8);
  s.window.cascadiaLatest({ok: true, latest: 'v2'});
  s.touch('touchstart', [finger()]);
  s.advance(1200);
  s.get('update').emit('click');
  s.get('rollback').emit('click');
  s.touch('touchstart', [finger(1)]);
  assert.equal(s.frames.length, 0);
  assert.deepEqual(s.commands, ['cascadia:latest:stable']);
  s.get('ask-no').emit('click');
  s.get('rollback').emit('click');
  assert.deepEqual(s.commands, ['cascadia:latest:stable', 'cascadia:rollback']);
});

test('cancel discards an unsaved notice preference', () => {
  const s = openNotice();
  s.get('ask-check').checked = true;
  s.get('ask-no').emit('click');
  s.touch('touchstart', [finger()]);
  s.advance(1200);
  assert.equal(s.get('ask-check').checked, false);
});
