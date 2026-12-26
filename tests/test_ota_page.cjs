// HTTP and DOM stand-ins. All page event handlers come from web/ota.js.
const fs = require('node:fs');
const vm = require('node:vm');
const assert = require('node:assert/strict');
const { spawn } = require('node:child_process');
const { createInterface } = require('node:readline');
const { once } = require('node:events');
const [host, web] = process.argv.slice(2);
const script = new vm.Script(fs.readFileSync(web, 'utf8'), {filename: 'web/ota.js'});

async function trial(target, mode) {
    const child = spawn(host, [], {stdio: ['pipe', 'pipe', 'inherit']});
    const exited = once(child, 'exit');
    const replies = createInterface({input: child.stdout})[Symbol.asyncIterator]();
    const fields = {};
    const element = id => fields[id] ??= {files: [], value: ''};
    const data = new Uint8Array(mode === 'large' ? 0x180001 : 288);
    data[0] = 0xe9;
    if (mode === 'large') data.set(new TextEncoder().encode('EPN-LAY2'), 288);
    element('target').value = String(target);
    element('file').files = [{size: data.length, arrayBuffer: async () => data.buffer}];
    if (mode === 'combined') element('extraBoot').files = element('file').files;
    const commands = [];
    let last, recheckDisabled, betweenTargets;
    let firmwareQueries = 0;
    async function fetch(path, options) {
        if (path === '/v1/capabilities') return new Response('{"ota_fast_batch":1}');
        if (path === '/v1/bmc/firmware') {
            assert.equal(options.method, 'GET');
            child.stdin.write(mode === 'previous' && !last ? 'seed\n' : 'status\n');
            last = JSON.parse((await replies.next()).value);
            ++firmwareQueries;
            if (firmwareQueries === 2 && ['recheck', 'unexpected', 'unknown'].includes(mode)) {
                // Keep the final status read pending while a queued click runs.
                await new Promise(resolve => setImmediate(resolve));
                recheckDisabled = element('abort').disabled;
                element('abort').onclick();
                if (mode === 'unexpected') return new Response('{"staged":true,"committed":false}');
                if (mode === 'unknown') return new Response('{}');
            }
            const layout = mode === 'large' ? {bmc_layout: 2, bmc_slot_size: 0x1e0000, bmc_migration: 0} : {};
            return new Response(JSON.stringify({...layout, staged: Boolean(last.staged), committed: Boolean(last.committed)}));
        }
        const action = path === '/v1/control' ? options.body :
            path === '/v1/status' ? 'status' : 'wire ' + Buffer.from(options.body).toString('hex');
        child.stdin.write(action + '\n');
        const line = await replies.next();
        assert(!line.done);
        if (action === 'ota-status') {
            commands.push(action);
            return new Response('OK ' + (mode === 'stale' ? line.value.replace(/session=\d+/, 'session=0') : line.value));
        }
        last = JSON.parse(line.value);
        if (action.startsWith('ota-combine ')) betweenTargets = !element('abort').disabled;
        if (mode === 'early' && path === '/v1/channels/ota' && options.body[4] === 12) {
            assert.equal(element('abort').disabled, false);
            element('abort').onclick();
        }
        if (path !== '/v1/control') return new Response(Buffer.from(last.status, 'hex'));
        commands.push(action.split(' ')[0] + (last.rc ? '(拒绝)' : ''));
        if (action === 'ota-finish' && mode !== 'normal') {
            assert.equal(last.rc, 0);
            assert.equal(last.pending, 0);
            assert.equal(element('abort').disabled, true);
            element('abort').onclick();  // A queued click must also be harmless.
            if (mode === 'lost' || mode === 'stale') throw new Error('lost reply');
        }
        const reply = action === 'ota-bmc' ? 'ota-bmc: ESP_OK combine=1' : action;
        return new Response(last.rc ? 'control_failed' : 'OK ' + reply, {status: last.rc ? 409 : 200});
    }
    try {
        script.runInNewContext({
            crypto: require('node:crypto').webcrypto, document: {getElementById: element},
            location: {protocol: 'http:', hash: '#token=simulation', pathname: '/', search: ''},
            history: {replaceState() {}}, fetch, URLSearchParams, AbortController,
            TextEncoder, TextDecoder, setTimeout, clearTimeout
        });
        await element('start').onclick();
        if (target === 5) {
            assert.deepEqual(commands, ['ota']);
            assert.equal(firmwareQueries, 0);
            assert.equal(element('boot').disabled, true);
            assert.match(element('notice').textContent, /未写入 NAND/);
            console.log('verify only', commands);
            return;
        }
        if (mode === 'combined') assert.equal(betweenTargets, true);
        if (['recheck', 'unexpected', 'unknown'].includes(mode)) {
            assert.equal(firmwareQueries, 2);
            assert.equal(recheckDisabled, true, 'abort must be disabled before the final query');
            assert.equal(element('abort').disabled, true);
            if (mode !== 'recheck') {
                assert.deepEqual(commands, ['ota']);
                assert.equal(element('boot').disabled, true);
                assert.match(element('notice').textContent, /停止提交|暂存状态未知/);
                console.log(mode, 'blocked', commands);
                return;
            }
        }
        const bmc = target === 7;
        if (bmc) assert.equal(firmwareQueries, 1);
        const early = mode === 'early';
        const query = mode === 'lost' || mode === 'stale';
        assert.deepEqual(commands, [...(mode === 'previous' ? ['ota-abort'] : []),
            bmc ? 'ota-bmc' : 'ota', ...(mode === 'combined' ? ['ota-combine'] : []),
            early ? 'ota-abort' : 'ota-finish',
            ...(query ? ['ota-status'] : [])]);
        assert.equal(Boolean(last.pending), early);
        assert.equal(Boolean(last.finished), !early);
        assert.equal(Boolean(last.committed), !early && bmc);
        assert.equal(element('boot').disabled, early || mode === 'stale');
        const notice = element('notice').textContent;
        assert(notice.includes(early ? '已中止' : mode === 'stale' ? '提交结果未确认' : '已提交'), notice);
        console.log('OTA', target, mode, commands.join(' → '), 'notice=' + notice);
    } finally {
        child.stdin.end();
        const [rc] = await exited;
        assert.equal(rc, 0);
    }
}

(async () => {
    await trial(1, 'previous');
    await trial(7, 'combined');
    await trial(7, 'large');
    await trial(5, 'verify');
    for (const mode of ['recheck', 'unexpected', 'unknown']) await trial(1, mode);
    for (const target of [1, 7]) for (const mode of ['normal', 'early', 'late', 'lost', 'stale'])
        await trial(target, mode);
})().catch(error => { console.error(error); process.exitCode = 1; });
