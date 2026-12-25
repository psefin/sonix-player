'use strict';
const test = require('node:test');
const assert = require('node:assert/strict');
const bridge = require('./bridge');

test('pairing, output selection, artwork, seek updates, transport and disconnect', async t => {
    const app = bridge('test-token', 'R3');
    await new Promise(resolve => app.server.listen(0, '127.0.0.1', resolve));
    t.after(() => app.server.close());
    const url = 'http://127.0.0.1:' + app.server.address().port + '/sonix';
    const post = (body, token = 'test-token') =>
        fetch(url, {method: 'POST', headers: {authorization: 'Bearer ' + token}, body});
    const status = async () => (await post('status')).json();
    assert.equal((await post('next', 'bad')).status, 403);
    assert.equal((await status()).online, false);
    const calls = [];
    let change;
    const core = {services: {
        RoonApiTransport: {
            subscribe_zones(cb) { change = cb; },
            control(zone, action, cb) { calls.push([zone.zone_id, action]); cb(false); },
            seek(zone, mode, seconds, cb) { calls.push([zone.zone_id, mode, seconds]); cb(false); }
        },
        RoonApiImage: {
            get_image(key, opts, cb) { cb(false, opts.format, Buffer.from(key)); }
        }
    }};
    app.pair(core);
    const zone = {zone_id: 'target', state: 'playing', outputs: [{display_name: 'R3'}],
        is_seek_allowed: true, now_playing: {three_line: {line1: '曲目', line2: 'Artist', line3: 'Album'},
            length: 185, image_key: 'jpeg'}};
    change('Subscribed', {zones: [{zone_id: 'other', outputs: [{display_name: 'Kitchen'}]}, zone]});
    change('Changed', {zones_seek_changed: [{zone_id: 'target', seek_position: 17}]});
    assert.deepEqual(await status(), {online: true, playing: true, title: '曲目', artist: 'Artist',
        album: 'Album', duration: 185, position: 17, seekable: true, art: 'jpeg'});
    assert.equal(await (await post('cover')).text(), 'jpeg');
    for (const cmd of ['next', 'previous', 'playpause', 'seek 12']) assert.equal((await post(cmd)).status, 200);
    assert.equal((await post('seek 186')).status, 400);
    change('Changed', {zones_added: [{...zone, zone_id: 'duplicate'}]});
    await post('next');
    assert.equal((await status()).online, false);
    assert.deepEqual(calls, [['target', 'next'], ['target', 'previous'], ['target', 'playpause'],
        ['target', 'absolute', 12]]);
    change('Changed', {zones_removed: ['duplicate']});
    assert.equal((await status()).online, true);
    app.unpair(core);
    assert.equal((await status()).online, false);
});
