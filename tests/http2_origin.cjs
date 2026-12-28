// A loopback origin that records the actual socket and negotiated protocol for each request.
const fs = require('node:fs');
const http2 = require('node:http2');
const https = require('node:https');
const tls = {key: fs.readFileSync('loopback.key'), cert: fs.readFileSync('loopback.pem')};
const files = new Map(fs.readdirSync('.').filter(n => /\.(m3u8|ts|mpd|m4s)$/.test(n))
                    .map(n => [n, fs.readFileSync(n)]));
let nextSocket = 0;
const sockets = new WeakMap();
const gates = new Map();
const log = fs.openSync("requests.jsonl", "w");

function serve(req, res) {
    const [, group, name] = req.url.split('/');
    const socket = req.stream ? req.stream.session : req.socket;
    if (!sockets.has(socket)) sockets.set(socket, ++nextSocket);
    const data = files.get(name);
    if (!data) return res.writeHead(404).end();
    const media = name.endsWith('.ts');
    const gate = gates.get(group) || [];
    gates.set(group, gate);
    fs.writeSync(log, JSON.stringify({group, name, socket: sockets.get(socket), version: req.httpVersion,
                                      waiting: gate.length, range: req.headers.range}) + "\n");
    const reply = () => {
        if (res.destroyed) return;
        const ranged = req.headers.range === 'bytes=0-';
        if (ranged) res.setHeader('content-range', `bytes 0-${data.length - 1}/${data.length}`);
        res.writeHead(ranged ? 206 : 200, {'content-length': data.length, etag: '"fixture"'});
        res.end(data);
    };
    // Never reply to the first wave until all requested streams are open.
    const expected = Number(group.split('-')[1]);
    if (media && gate.length < expected) {
        gate.push(reply);
        if (gate.length === expected) {
            if (group.startsWith('cancel-')) {
                res.writeHead(404).end();
                return; // the other streams must be cancelled by the downloader
            }
            for (const send of gate) send();
        }
    } else {
        reply();
    }
}

const servers = [http2.createSecureServer({...tls, allowHTTP1: true}, serve),
                 https.createServer({...tls, ALPNProtocols: ['http/1.1']}, serve),
                 http2.createServer({settings: {maxConcurrentStreams: 3}}, serve)];
Promise.all(servers.map(s => new Promise(resolve => s.listen(0, '127.0.0.1', resolve))))
    .then(() => console.log(JSON.stringify(servers.map(s => s.address().port))));
