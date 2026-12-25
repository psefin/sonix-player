'use strict';
const http = require('node:http');
const fs = require('node:fs');
const crypto = require('node:crypto');
const net = require('node:net');

// Match one explicitly named output. Never fall back to the first playing zone.
function bridge(token, name) {
    const zones = new Map();
    let core;
    function pair(next) {
        core = next;
        zones.clear();
        if (!core) return;
        core.services.RoonApiTransport.subscribe_zones((event, data) => {
            if (core !== next) return;
            if (event === 'Unsubscribed' || event === 'Subscribed') zones.clear();
            if (!data) return;
            for (const id of data.zones_removed || []) zones.delete(id);
            for (const group of [data.zones, data.zones_added, data.zones_changed]) {
                for (const z of group || []) zones.set(z.zone_id, z);
            }
            for (const change of data.zones_seek_changed || []) {
                const song = zones.get(change.zone_id)?.now_playing;
                if (song) song.seek_position = change.seek_position;
            }
        });
    }

    const server = http.createServer(async (req, res) => {
        function fail(code) { res.writeHead(code).end(); }
        if (req.method !== 'POST' || req.url !== '/sonix') return fail(404);
        if (req.headers.authorization !== 'Bearer ' + token) return fail(403);
        if (!(Number(req.headers['content-length']) <= 32)) return fail(413);
        let command = '';
        try {
            for await (const chunk of req) command += chunk;
        } catch { return fail(400); }
        const matches = [...zones.values()].filter(z =>
            z.outputs?.some(o => o.display_name === name || o.output_id === name));
        const zone = matches.length === 1 ? matches[0] : null;
        res.setTimeout(2000, () => res.destroy());
        if (!zone || !core) return res.end('{"online":false}');
        const transport = core.services.RoonApiTransport;
        const song = zone.now_playing || {};
        const lines = song.three_line || song.two_line || song.one_line || {};
        const status = () => res.end(JSON.stringify({
            online: true, playing: zone.state === 'playing', seekable: zone.is_seek_allowed,
            title: lines.line1, artist: lines.line2, album: lines.line3,
            position: Math.floor(song.seek_position || 0), duration: Math.floor(song.length || 0),
            art: song.image_key
        }));
        if (command === 'status') return status();
        if (command === 'cover' && song.image_key) {
            const opts = {scale: 'fill', width: 300, height: 300, format: 'image/jpeg'};
            return core.services.RoonApiImage.get_image(song.image_key, opts, (error, type, bytes) => {
                if (error || type !== 'image/jpeg' || !bytes) return fail(502);
                res.setHeader('Content-Type', type);
                res.end(bytes);
            });
        }
        function completed(error) {
            if (error) console.warn('Roon command failed', command, error);
            status();
        }
        if (['playpause', 'previous', 'next'].includes(command))
            return transport.control(zone, command, completed);
        if (/^seek [0-9]+$/.test(command) && zone.is_seek_allowed) {
            const seconds = Number(command.slice(5));
            if (seconds <= song.length) return transport.seek(zone, 'absolute', seconds, completed);
        }
        fail(400);
    });
    return {server, pair, unpair(old) { if (old === core) pair(null); }};
}

if (require.main === module) {
    process.chdir(__dirname);
    const ip = process.env.SONIX_IP;
    if (!net.isIPv4(ip) || ip === '0.0.0.0') throw Error('Set SONIX_IP to this host’s LAN IPv4 address');
    const Roon = require('node-roon-api');
    const Transport = require('node-roon-api-transport');
    const Image = require('node-roon-api-image');
    const path = 'sonix-roon.txt';
    const token = fs.existsSync(path) ? fs.readFileSync(path, 'utf8').trim().split(/\s+/)[1]
                                     : crypto.randomBytes(32).toString('hex');
    if (!/^[a-f0-9]{64}$/.test(token)) throw Error('Invalid sonix-roon.txt');
    fs.writeFileSync(path, ip + ' ' + token + '\n', {mode: 0o600});
    const app = bridge(token, process.env.SONIX_OUTPUT || 'Sonix R3 Pro II');
    const roon = new Roon({
        extension_id: 'org.sonix.r3proii', display_name: 'Sonix R3 Pro II',
        display_version: '0.1.0', publisher: 'Sonix Player', email: '', log_level: 'none',
        core_paired: app.pair, core_unpaired: app.unpair
    });
    roon.init_services({required_services: [Transport, Image]});
    app.server.listen(9339, ip, () => console.log('Copy sonix-roon.txt to the SD card and enable the Roon extension.'));
    roon.start_discovery();
}
module.exports = bridge;
