"""Node-executed tests for the schedule helpers in the diagnostics page script."""
import json
import re
import subprocess
import unittest
from test_regressions import ROOT


def page_script():
    source = (ROOT / 'main/diag_webserver.cpp').read_text()
    section = source[source.index('"<script>"'):source.index('"</script>"')]
    page = ''.join(json.loads(s) for s in re.findall(r'"(?:[^"\\]|\\.)*"', section))
    script = page.split('<script>')[1].split('</script>')[0]
    return script.replace('refresh();setInterval(', 'setInterval(')


HARNESS = r'''
const assert = require('assert');
const elements = new Map();
global.setInterval=()=>{};
global.setTimeout=(f)=>f();
global.document={getElementById(id){if(!elements.has(id)) elements.set(id,{textContent:'',checked:false,style:{},value:'',focus(){}});return elements.get(id);},
 createElement(){return {click(){},remove(){}};},body:{appendChild(){}},addEventListener(){}};
'''


def run_node(body):
    result = subprocess.run(['node', '-e', HARNESS + page_script() + '\n' + body],
                            capture_output=True, text=True)
    return result


class ScheduleUiTests(unittest.TestCase):
    def check(self, body):
        r = run_node(body)
        self.assertEqual(r.returncode, 0, r.stderr)

    def test_suggest_timezone(self):
        self.check(r'''
const PT = TZ_MAP['America/Los_Angeles'];
assert.equal(suggestTimezone('UTC0', false, 'America/Los_Angeles'), PT);
assert.equal(suggestTimezone('UTC0', true, 'America/Los_Angeles'), '');
assert.equal(suggestTimezone('EST5EDT,M3.2.0,M11.1.0', false, 'America/Los_Angeles'), '');
assert.equal(suggestTimezone('UTC0', false, 'Mars/Olympus'), '');
assert.equal(suggestTimezone('UTC0', false, ''), '');
assert.equal(suggestTimezone('UTC0', false, 'UTC'), '');
''')

    def test_render_schedule_info(self):
        self.check(r'''
const el = document.getElementById('scInfo');
renderScheduleInfo({clock_synced:true, close_schedule_enabled:true, close_schedule_time:'23:00',
                    timezone:'PST8PDT,M3.2.0,M11.1.0', local_time:'2026-10-11 20:15:00'});
assert(el.textContent.includes('Closes at 23:00 device time'), el.textContent);
assert(el.textContent.includes('PST8PDT,M3.2.0,M11.1.0'), el.textContent);
assert(el.textContent.includes('Device time now: 2026-10-11 20:15:00'), el.textContent);
renderScheduleInfo({clock_synced:true, close_schedule_enabled:false, timezone:'UTC0', local_time:'T1'});
assert(el.textContent.includes('Device local time: T1') && el.textContent.includes('UTC0'), el.textContent);
renderScheduleInfo({clock_synced:false, close_schedule_enabled:true, timezone:'UTC0'});
assert(el.textContent.startsWith('Clock not synced yet'), el.textContent);
''')

    def test_log_helpers_and_peer_url_sanitization(self):
        self.check(r'''
assert.equal(safeLogFilename('Single Garage Door'), 'single-garage-door-log.txt');
assert.equal(safeLogFilename('  Bay #2 / West!  '), 'bay-2-west-log.txt');
assert.equal(safeLogFilename(''), 'gdo-log.txt');

const sample = [
  'I (1043) test_main: Door raw: Closed',
  'W (1093) HOMEKIT: Learn Mode NOT supported',
  'E (2100) gdolib: RX checksum error',
  'D (2105) wifi: beacon rx'
].join('\n');
assert.equal(logLineLevel('E (1) tag: boom'), 'err');
assert.equal(logLineLevel('W (1) tag: warn'), 'warn');
assert.equal(logLineLevel('I (1) tag: info'), 'info');
assert.equal(logLineLevel('D (1) tag: dbg'), 'dbg');
assert.equal(filterLogLines(sample, '', 'all').length, 4);
assert.equal(filterLogLines(sample, '', 'info').length, 3);
assert.equal(filterLogLines(sample, '', 'warn').length, 2);
assert.equal(filterLogLines(sample, '', 'err').length, 1);
assert.deepEqual(filterLogLines(sample, 'homekit', 'warn'), ['W (1093) HOMEKIT: Learn Mode NOT supported']);

assert.equal(sanitizePeerUrl('192.168.20.168:8080'), 'http://192.168.20.168:8080/');
assert.equal(sanitizePeerUrl('http://gdo-blaq-e21ffc.local:8080/foo'), 'http://gdo-blaq-e21ffc.local:8080/');
assert.equal(sanitizePeerUrl('https://door.lan:8443'), 'https://door.lan:8443/');
assert.equal(sanitizePeerUrl('javascript:alert(1)'), '');
assert.equal(sanitizePeerUrl('data:text/html,hi'), '');
assert.equal(sanitizePeerUrl(''), '');
''')

    def test_tz_dropdown_and_overview_controls(self):
        self.check(r'''
const sel = document.getElementById('scTzPreset');
sel.options = [{value:'EST5EDT,M3.2.0,M11.1.0'}, {value:'UTC0'}, {value:'__custom__'}];
const customRow = document.getElementById('scTzCustomRow');
syncTzDropdown('EST5EDT,M3.2.0,M11.1.0');
assert.equal(sel.value, 'EST5EDT,M3.2.0,M11.1.0');
assert.equal(customRow.style.display, 'none');
syncTzDropdown('JST-9');
assert.equal(sel.value, '__custom__');
assert.equal(document.getElementById('scTz').value, 'JST-9');
assert.equal(customRow.style.display, 'flex');

// Overview controls disable when unsynced and reflect states when synced.
updateOverviewControls({gdo_synced:false, door:'Closed', light:'Off', lock:'Unlocked'});
assert.equal(document.getElementById('btnDoor').disabled, true);
assert.equal(document.getElementById('btnLight').disabled, true);
assert.equal(document.getElementById('btnLock').disabled, true);

updateOverviewControls({gdo_synced:true, door:'Closed', light:'On', lock:'Locked'});
assert.equal(document.getElementById('btnDoor').disabled, false);
assert.equal(document.getElementById('btnDoor').textContent, 'Open Door');
assert.equal(document.getElementById('btnLight').textContent, 'Turn Off');
assert.equal(document.getElementById('btnLock').textContent, 'Unlock Remotes');

// Cancelling confirmation on controlDoor() must not send any POST.
let posted = [];
global.fetch = async (url, opts) => { posted.push({url, opts}); return {ok:true, status:200, text:async()=>'OK', json:async()=>({})}; };
global.confirm = () => false;
lastStatus = {gdo_synced:true, door:'Closed', device_name:'Single Garage Door'};
adminToken = 'secret-token';
(async()=>{
  await controlDoor();
  assert.equal(posted.length, 0);
  global.confirm = () => true;
  await controlDoor();
  assert(posted.some(p => p.url === '/control/door' && p.opts.body === 'action=open' && p.opts.headers['X-GDO-Token'] === 'secret-token'));
})().catch(e => { console.error(e); process.exit(1); });
''')
