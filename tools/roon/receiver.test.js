'use strict';
const test = require('node:test');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const {execFileSync, execFile} = require('node:child_process');
const bridge = require('./bridge');

function buildReceiver(dir) {
    const binary = path.join(dir, 'sonix-squeezelite');
    const objects = ['remote/squeezelite', 'remote/roon_ws', 'remote/roon_native',
        'remote/roon_diag', 'core/sha1', 'core/json', 'net/netdiag', 'net/linkstats', 'net/http', 'net/tls'];
    execFileSync('gcc', ['-I.', path.join(__dirname, 'receiver_test.c'),
        ...objects.map(x => 'build_host/system/' + x + '.o'), '-lpthread', '-ldl', '-o', binary],
        {cwd: path.resolve(__dirname, '../../sonix-player')});
    return binary;
}

test('Sonix control worker, PCM handoff, idle release and local takeover', async t => {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'sonix-receiver-'));
    t.after(() => fs.rmSync(dir, {recursive: true, force: true}));
    const binary = buildReceiver(dir);
    const token = 'a'.repeat(64);
    fs.writeFileSync(path.join(dir, 'sonix-roon.txt'), '127.0.0.1 ' + token);
    const app = bridge(token, 'R3');
    const zone = {zone_id: 'z', outputs: [{display_name: 'R3'}],
        now_playing: {three_line: {line1: '曲目'}, length: 120, image_key: 'image'}};
    app.pair({services: {
        RoonApiTransport: {
            subscribe_zones(cb) { cb('Subscribed', {zones: [zone]}); },
            control(z, cmd, cb) {
                if (cmd === 'next') z.now_playing.three_line.line1 = 'Next';
                cb(false);
            }
        },
        RoonApiImage: {get_image(key, opts, cb) { cb(false, opts.format, Buffer.from('jpeg')); }}
    }});
    await new Promise((resolve, reject) => app.server.once('error', reject).listen(9339, '127.0.0.1', resolve));
    t.after(() => app.server.close());
    await require('node:util').promisify(execFile)(binary, [], {cwd: dir, timeout: 10000});
});

test('native SOOD, registration, subscription, art, controls and persisted authorization', async t => {
    const assert = require('node:assert/strict');
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'sonix-native-'));
    t.after(() => fs.rmSync(dir, {recursive: true, force: true}));
    const binary = buildReceiver(dir);
    const udp = require('node:dgram').createSocket('udp4');
    const server = new (require('ws').Server)({host:'127.0.0.1', port:0, path:'/api'});
    t.after(() => { udp.close(); server.close(); });
    await new Promise(resolve => udp.bind(0, '127.0.0.1', resolve));
    udp.on('message', (q, peer) => {
        const service = '00720724-5143-4a9b-abac-0e50cba674bb';
        assert.ok(q.includes('SOOD\x02Q\x10query_service_id\x00\x24'+service));
        const prop = (k,v) => String.fromCharCode(k.length)+k+String.fromCharCode(0,v.length)+v;
        udp.send('SOOD\x02R'+prop('service_id',service)+prop('unique_id','core')+
            prop('http_port',String(server.address().port)),peer.port,peer.address);
    });
    let registrations = 0;
    server.on('connection', ws => {
        const round = registrations;
        const output_id = round < 2 ? 'r3' : 'replacement';
        const device = {output_id,display_name:round === 0 ? 'Sonix R3 Pro II' : '我的海贝'};
        const other = {zone_id:'other',outputs:[{output_id:'room',display_name:'Sonix R3 Pro II'}]};
        const zone = {zone_id:'z',outputs:[device],is_seek_allowed:true,
            now_playing:{length:120,image_key:'image',three_line:{line1:'曲目'}}};
        const commands = [];
        let level = 0;
        let stale, duplicate = true, subscription, queueReads = 0;
        function send(id, name, obj, type='application/json') {
            const body = type === 'image/jpeg' ? obj : JSON.stringify(obj);
            const verb = ([2,3].includes(id) || ['Subscribed','Changed'].includes(name)) ? 'CONTINUE' : 'COMPLETE';
            ws.send(Buffer.from('MOO/1 '+verb+' '+name+'\nRequest-Id: '+id+'\nContent-Type: '+type+
                '\nContent-Length: '+Buffer.byteLength(body)+'\n\n'+body));
        }
        ws.on('message', data => {
            const [head,body] = data.toString().split('\n\n');
            const id = Number(head.match(/Request-Id: (\d+)/)[1]);
            const req = body && JSON.parse(body);
            switch (head.split('\n')[0].split('/').pop()) {
            case 'info': return send(id,'Success',{core_id:'core'});
            case 'register':
                assert.ok(req.optional_services.includes('com.roonlabs.browse:1'));
                assert.equal(req.token,registrations++ ? 'saved' : undefined);
                send(id,'AwaitingAuthorization',{});
                return send(id,'Registered',{core_id:'core',token:'saved'});
            case 'subscribe_zones':
                if (round === 2) return send(id,'Subscribed',{zones:[other,zone]});
                send(id,'Subscribed',{zones:round ? [] : [other,zone]});
                return send(id,'Changed',{zones_removed:['other']});
            case 'browse':
                assert.equal(req.hierarchy,'browse');
                assert.equal(req.zone_or_output_id,output_id);
                if (round === 3) return send(id,'InvalidRequest',{});
                if (req.pop_all) level = 0;
                else if (req.pop_levels === 1) level--;
                else if (req.item_key === 'find') {
                    assert.equal(req.input,'曲 "A"');
                    level++;
                } else {
                    assert.equal(req.item_key,'play"now');
                    assert.equal(level,1);
                    return send(id,'Success',{action:'message',message:'Playing'});
                }
                return send(id,'Success',{action:'list',list:{level,count:level ? 1 : 17}});
            case 'load': {
                assert.equal(req.hierarchy,'browse');
                assert.equal(req.count,16);
                assert.equal(req.set_display_offset,req.offset);
                const items = level ? [{title:'Play now',hint:'action',item_key:'play"now'}] :
                    req.offset === 16 ? [{title:'Search',input_prompt:{prompt:'Search'},item_key:'find'}] :
                    Array(16).fill({title:'Heading',hint:'header',item_key:'ignored'});
                return send(id,'Success',{offset:req.offset,items,
                    list:{title:level ? 'Results' : 'Library',count:level ? 1 : 17,level}});
            }
            case 'subscribe_queue':
                assert.equal(req.zone_or_output_id,output_id);
                assert.equal(req.max_item_count,32);
                subscription = req.subscription_key;
                if (queueReads++) return send(id,'Subscribed',{items:[]});
                send(id,'Subscribed',{items:[{two_line:{line1:'曲目',line2:'Sonix'}}]});
                return setTimeout(() => send(id,'Changed',{changes:[]}),75);
            case 'unsubscribe_queue':
                assert.equal(req.subscription_key,subscription);
                return send(id,'Success',{});
            case 'get_image':
                assert.equal(req.width,480);
                assert.equal(duplicate,false);
                if (req.image_key === 'old') {
                    stale = id;
                    return send(3,'Changed',{zones_changed:[zone]});
                }
                assert.equal(req.image_key,'image');
                send(3,'Changed',{zones_seek_changed:[{zone_id:'z',seek_position:17}]});
                send(id,'Success','jpeg','image/jpeg');
                return send(stale,'Success','stale','image/jpeg');
            case 'seek':
            case 'control':
                assert.equal(req.zone_or_output_id,output_id);
                commands.push(req.control || req.seconds);
                send(id,'Success',{});
                if (req.control === 'next') {
                    assert.deepEqual(commands,['playpause','previous',22,'next']);
                    zone.now_playing.three_line.line1='Next';
                    send(3,'Changed',{zones_changed:[zone]});
                }
                return;
            case 'get_zones':
                if (duplicate) {
                    duplicate = false;
                    const old = {...zone,now_playing:{...zone.now_playing,image_key:'old'}};
                    return send(id,'Success',{zones:round ? [other,old] : [old]});
                }
                return send(id,'Success',{zones:[zone]});
            default: assert.fail(head);
            }
        });
    });
    for (let i=0;i<4;i++) await require('node:util').promisify(execFile)(binary, [], {
        cwd:dir, timeout:10000, env:{...process.env,SONIX_TEST_ROUND:String(i),SONIX_TEST_SOOD_PORT:String(udp.address().port)}});
    assert.equal(registrations,4);
});
