// quic_browser.cjs <playwright-core> <browser> <quic_load>: a real browser against quic_load serve, by hand. It
// opens WebTransport the way gateway/web/edge.mjs does, hears bursts, is answered, and closes.
const { spawn } = require('child_process'), http = require('http');
const [, , playwright, browserPath, load, port = '47600'] = process.argv;
(async () => {
  const server = spawn(load, ['serve', '127.0.0.1', port, '--seconds', '8', '--burst', '30', '--bytes', '1150']);
  let log = '';
  server.stdout.on('data', d => { log += d; });
  while (!/sha256 \w{64}/.test(log)) await new Promise(r => setTimeout(r, 50));
  const pin = log.match(/sha256 (\w{64})/)[1];
  const page = http.createServer((q, r) => { r.setHeader('content-type', 'text/html'); r.end('<p>'); }).listen(0, '127.0.0.1');
  await new Promise(r => page.on('listening', r));
  const browser = await require(playwright).chromium.launch({ headless: true, executablePath: browserPath });
  const tab = await browser.newPage();
  await tab.goto(`http://127.0.0.1:${page.address().port}/`);
  const result = await tab.evaluate(async ([pin, port]) => {
    const value = Uint8Array.from(pin.match(/../g), h => parseInt(h, 16)), started = performance.now();
    const t = new WebTransport(`https://127.0.0.1:${port}/game?group=0123456789abcdef0123456789abcdef`,
      { requireUnreliable: true, serverCertificateHashes: [{ algorithm: 'sha-256', value }] });
    await t.ready;
    const ready = performance.now() - started, limit = t.datagrams.maxDatagramSize;
    if ('incomingHighWaterMark' in t.datagrams) t.datagrams.incomingHighWaterMark = 512;
    const writer = (t.datagrams.createWritable?.() ?? t.datagrams.writable).getWriter(), reader = t.datagrams.readable.getReader();
    let big = 0, wrong = 0, echoes = 0, sent = 0;
    const waiting = new Map(), trips = [];
    const every = setInterval(() => { const text = `ping ${sent++}`; waiting.set(text, performance.now()); writer.write(new TextEncoder().encode(text)); }, 50);
    const end = performance.now() + 5000;
    while (performance.now() < end) {
      const { value: data, done } = await reader.read();
      if (done) break;
      if (data.byteLength === 1150) { big++; continue; }
      const text = new TextDecoder().decode(data);
      if (waiting.has(text)) { echoes++; trips.push(performance.now() - waiting.get(text)); } else wrong++;
    }
    clearInterval(every);
    t.close();
    trips.sort((a, b) => a - b);
    return { ready, limit, big, wrong, echoes, sent, median: trips[trips.length >> 1] };
  }, [pin, port]);
  console.log(browser.version(), JSON.stringify(result));
  await new Promise(r => server.on('exit', r));
  console.log(log);
  await browser.close();
  page.close();
  const good = result.big > 2900 && result.wrong === 0 && result.echoes >= result.sent - 2 && /closed: 0/.test(log);
  console.log(good ? 'ok' : 'FAILED');
  process.exit(good ? 0 : 1);
})().catch(e => { console.log('FAILED', String(e).slice(0, 500)); process.exit(1); });
