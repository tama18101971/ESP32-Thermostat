"""Offline browser test for the independent recovery page. Run from the repository root."""
import hashlib
import json
import struct
import sys
from pathlib import Path
from urllib.parse import urlsplit

from playwright.sync_api import sync_playwright, expect
sys.path.insert(0, str(Path('scripts').resolve()))
from gzip_data import build_ui_package

out = Path('work/ota-ui')
out.mkdir(exist_ok=True, parents=True)
html = Path('src/web/recovery_page.h').read_text(encoding='utf-8').split('R"RECOVERY(')[1].split(')RECOVERY"')[0]
status = json.loads(Path('docs/aura-orbit-handoff/audit/mock-data/status-normal-heating.json').read_text())
status['system']['firmware'] = '2.6.0'
state = dict(profile='esp32dev', layout=1, api=1, firmware='2.5.2', resetReason='software_restart',
             phase='normal', rollback='unknown', running=dict(build='1234', address=65536, state='valid'),
             filesystem=dict(mounted=True, total=917504, used=507904), otaMax=1550000,
             stage='idle', error='', canUpdate=True, relayLocked=False,
             active=dict(id='6.2.13-aaaaaaaaaa', directory='/ui_b'), candidate=dict(id=''),
             available=[dict(id='6.2.12-bbbbbbbbbb', directory='/ui_a')])
build_ui_package('data32', out/'thermostat-ui.bin', 1, 1)
ui = (out/'thermostat-ui.bin').read_bytes()
release = ui[12:36].split(b'\0')[0].decode()
errors, posts, paths = [], [], []
offline = False
origin = 'http://aura.test'
key = 'a' * 16


def route(r):
    req = r.request
    url = urlsplit(req.url)
    path = url.path
    assert url.hostname == 'aura.test'
    paths.append(path)
    if path == '/api/ota/access':
        assert req.method == 'GET'
        if req.headers.get('x-auth-token') != key:
            return r.fulfill(status=401, json=dict(error='unauthorized'))
        return r.fulfill(json=dict(ok=True))
    if req.method == 'POST':
        posts.append(path)
        assert req.headers['x-auth-token'] == key
        if path == '/api/ota/ui':
            assert req.post_data_buffer == ui
            state.update(candidate=dict(id=release), trialMs=119000)
        elif path == '/api/ota/ui/cancel':
            state['candidate'] = dict(id='')
        elif path == '/api/ota/ui/commit':
            assert req.headers['x-ui-checked'] == release and url.query == 'release=' + release
            state['active'] = dict(id=release, directory='/ui_a')
            state['candidate'] = dict(id='')
        elif path == '/api/ota/firmware':
            assert req.headers['x-ota-size'] == '300000'
            assert req.headers['x-ota-sha256'] == hashlib.sha256(firmware).hexdigest()
            assert req.headers['x-ota-profile'] == 'esp32dev'
            assert req.headers['x-ota-api-min'] == req.headers['x-ota-api-max'] == '1'
            state.update(stage='written', canUpdate=False)
        elif path == '/api/ota/recovery-fs':
            assert url.query == 'erase=1'
            state.update(stage='written', canUpdate=False)
        else:
            assert path == '/api/ota/ui/select'
        return r.fulfill(json=dict(ok=True, result='written'))
    if path in ('/recovery', '/'):
        return r.fulfill(content_type='text/html; charset=utf-8', body=html)
    if path == '/api/ota/status':
        if offline:
            return r.abort()
        return r.fulfill(json=state)
    if path == '/api/status':
        return r.fulfill(json=status)
    if path == '/index.html':
        body = Path('data32/index.html').read_text(encoding='utf-8').replace(
            '<html lang="ru">', '<html lang="ru" data-ui-release="'+release+'">')
        return r.fulfill(content_type='text/html; charset=utf-8', body=body)
    if path.endswith(('.js', '.css', '.ico')):
        return r.fulfill(path=Path('data32') / Path(path).name)
    return r.abort()


def image_pair(name, size):
    payload = bytes(size)
    meta = dict(format=1, type='firmware' if name == 'firmware' else 'filesystem', size=size,
                layout=1, profile='esp32dev', apiMin=1, apiMax=1, sha256=hashlib.sha256(payload).hexdigest())
    return [dict(name=name+'.bin', mimeType='application/octet-stream', buffer=payload),
            dict(name=name+'.json', mimeType='application/json', buffer=json.dumps(meta).encode())]


def firmware_image(chip=0):
    payload = bytearray(300000 - 32)
    payload[0], payload[23] = 0xe9, 1
    struct.pack_into('<H', payload, 12, chip)
    struct.pack_into('<I', payload, 32, 0xabcd5432)
    struct.pack_into('<8s24sHHHH', payload, 288, b'THOTA01', b'esp32dev', 1, 1, 1, 0)
    payload[328:337] = b'THV12.6.0'
    payload[176:184] = bytes.fromhex('1122334455667788')
    return bytes(payload) + hashlib.sha256(payload).digest()


firmware = firmware_image()
with sync_playwright() as pw:
    browser = pw.chromium.launch(channel='msedge', headless=True)
    page = browser.new_page(viewport=dict(width=1280, height=850), service_workers='block')
    page.set_default_timeout(5000)
    page.on('pageerror', lambda e: errors.append(str(e)))
    page.route('**/*', route)
    page.add_init_script('window.WebSocket = class { close() {} };')
    page.goto(origin+'/recovery', wait_until='networkidle')
    expect(page.locator('#heading')).to_contain_text('Обновить термостат')
    expect(page.locator('#meter')).to_have_text('Комплект')
    expect(page.locator('#value')).to_have_text('2.5.2 / 6.2.13')
    page.click('[data-mode=ui]')
    expect(page.locator('#meter')).to_have_text('Web UI')
    expect(page.locator('#value')).to_have_text('6.2.13')
    page.click('[data-mode=filesystem]')
    expect(page.locator('#meter')).to_have_text('Свободно')
    expect(page.locator('#value')).to_contain_text('400')
    page.click('[data-mode=firmware]')
    expect(page.locator('#meter')).to_have_text('Прошивка')
    assert set(paths) == {'/recovery', '/api/ota/status'}
    page.screenshot(path=out/'desktop.png', full_page=True)
    cells = page.locator('#digits input')
    expect(cells).to_have_count(16)

    def paste(index, value):
        cells.nth(index).evaluate("""(field, text) => {
            const clipboardData = new DataTransfer();
            clipboardData.setData('text/plain', text);
            field.dispatchEvent(new ClipboardEvent('paste', {clipboardData, cancelable:true}));
        }""", value)

    def entered():
        return cells.evaluate_all("items => items.map(e=>e.value).join('')")

    sample = '0123AbCd4567eF89'
    cells.first.click()
    page.keyboard.type(sample[:8])
    expect(cells.nth(8)).to_be_focused()
    page.keyboard.press('Backspace')
    assert entered() == sample[:7]
    page.keyboard.type(sample[7] + '-' + sample[8:])
    assert entered() == sample
    page.click('#eye')
    expect(cells.last).to_have_attribute('type', 'text')
    page.click('#eye')
    for separator in ('', '-', '–', '—', ' ', ' − ', '‑', '  '):
        page.evaluate('clearKey()')
        paste(10, sample[:8] + separator + sample[8:])
        assert entered() == sample
    page.evaluate('clearKey()')
    paste(0, sample[:8])
    paste(8, sample[8:])
    assert entered() == sample
    paste(0, 'zzz')
    expect(page.locator('#keyHint')).to_have_class('error')
    assert entered() == sample
    page.evaluate('clearKey()')
    offline = True
    page.evaluate('refresh()')
    expect(page.locator('#status')).to_contain_text('Нет ответа')
    offline = False
    page.evaluate('refresh()')
    expect(page.locator('#link')).to_have_class('online')
    for width in (320, 390, 768):
        page.set_viewport_size(dict(width=width, height=844))
        for mode in ('ui', 'filesystem', 'firmware'):
            page.click('[data-mode='+mode+']')
            assert page.evaluate('document.documentElement.scrollWidth <= innerWidth')
        if width == 390:
            page.screenshot(path=out/'mobile.png', full_page=True)
            cells.first.click()
            page.keyboard.type(sample[:6])
            page.click('#eye')
            cells.nth(6).focus()
            page.screenshot(path=out/'key.png', full_page=True)
            page.evaluate('clearKey()')
    page.set_viewport_size(dict(width=1200, height=820))
    assert not page.evaluate('Boolean(crypto.subtle)')
    expect(page.locator('#files')).to_have_attribute('accept', '.bin')
    assert not page.locator('#files').evaluate('input => input.multiple')
    page.set_input_files('#files', dict(name='firmware.bin', mimeType='application/octet-stream', buffer=firmware))
    page.click('#next')
    expect(page.locator('#result')).to_have_class('error')
    paste(0, 'b' * 16)
    page.click('#next')
    expect(page.locator('#result')).to_contain_text('Проверьте ключ')
    assert not posts
    paste(0, key)
    for bad_image, error in ((firmware_image(5), 'другой платы'),
                             (firmware[:-1] + bytes([firmware[-1] ^ 1]), 'Контрольная сумма')):
        page.set_input_files('#files', dict(name='firmware.bin', mimeType='application/octet-stream', buffer=bad_image))
        expect(page.locator('#result')).to_contain_text(error)
        expect(page.locator('#next')).to_be_disabled()
        assert not posts
    page.set_input_files('#files', dict(name='firmware.bin', mimeType='application/octet-stream', buffer=firmware))
    page.click('#next')
    page.click('#cancel')
    assert not posts
    page.click('#next')
    page.click('#accept')
    expect(page.locator('#status')).to_contain_text('перезапуска')
    assert not entered()
    state.update(stage='idle', phase='pending')
    page.evaluate('refresh()')
    expect(page.locator('#status')).to_contain_text('проверяет')
    state.update(phase='confirmed', canUpdate=True, firmware='2.6.0',
                 running=dict(build='1122334455667788', address=1638400, state='valid'))
    page.evaluate('refresh()')
    expect(page.locator('#result')).to_contain_text('подтверждена')
    page.click('[data-mode=ui]')
    page.fill('#token', key)
    page.set_input_files('#files', dict(name='thermostat-ui.bin', mimeType='application/octet-stream', buffer=ui))
    page.click('#next')
    page.click('#accept')
    expect(page.locator('#commit')).to_be_enabled(timeout=12000)
    page.click('#commit')
    expect(page.locator('#trial')).to_be_hidden()
    page.click('[data-mode=filesystem]')
    expect(page.locator('#upload')).to_be_hidden()
    expect(page.locator('#releases')).to_be_hidden()
    expect(page.locator('#restoreSummary')).to_be_hidden()
    expect(page.locator('#select')).to_have_text('Вернуться к версии 6.2.12')
    page.fill('#token', key)
    page.click('#select')
    page.click('#accept')
    expect(page.locator('#heading')).to_contain_text('переключена')
    print('Opening main application', flush=True)
    page.goto(origin+'/index.html', wait_until='load')
    page.evaluate("() => { navigate('ota'); }")
    expect(page.locator('.ota-links a')).to_have_count(4)
    page.screenshot(path=out/'main.png', full_page=True)
    page.locator('.ota-links a').nth(2).click()
    expect(page.locator('#heading')).to_contain_text('Обновить интерфейс')
    page.click('#theme')
    paths.clear()
    state.update(active=dict(id='', directory='/recovery'), available=[], filesystem=dict(mounted=False))
    page.goto(origin+'/', wait_until='networkidle')
    assert set(paths) == {'/', '/api/ota/status'}
    expect(page.locator('#heading')).to_contain_text('Восстановить')
    page.screenshot(path=out/'recovery.png', full_page=True)
    page.fill('#token', key)
    damaged = image_pair('littlefs', 917504)
    damaged[0]['buffer'] = bytes(917503) + b'x'
    page.set_input_files('#files', damaged)
    expect(page.locator('#result')).to_contain_text('Контрольная сумма')
    expect(page.locator('#next')).to_be_disabled()
    page.set_input_files('#files', image_pair('littlefs', 917504))
    page.click('#next')
    expect(page.locator('#warning')).to_contain_text('удалены')
    page.click('#accept')
    expect(page.locator('#status')).to_contain_text('перезапуска')
    assert posts == ['/api/ota/firmware', '/api/ota/ui', '/api/ota/ui/commit',
                     '/api/ota/ui/select', '/api/ota/recovery-fs']
    # Build a combined file, including both checksums, and run a complete trial.
    state.update(active=dict(id='6.3.1-aaaaaaaaaa', directory='/ui_b'), available=[],
                 filesystem=dict(mounted=True, total=917504, used=507904),
                 firmware='2.5.3', running=dict(build='1234', address=65536, state='valid'),
                 stage='idle', phase='normal', canUpdate=True)
    meta = dict(type='update', profile='esp32dev', layout=1)
    for name, blob in [('firmware', firmware), ('thermostat-ui', ui)]:
        meta[name] = dict(size=len(blob), sha256=hashlib.sha256(blob).hexdigest())
    header = json.dumps(meta).encode()
    bundle = struct.pack('<8sI', b'AURAOTA1', len(header)) + header + firmware + ui
    page.goto(origin+'/recovery', wait_until='networkidle')
    page.set_viewport_size(dict(width=390, height=844))
    page.set_input_files('#files', dict(name='update.aura', mimeType='application/octet-stream', buffer=bundle))
    expect(page.locator('#summary')).to_contain_text('2.5.3 → 2.6.0')
    page.fill('#token', key)
    page.click('#next')
    page.click('#accept')
    expect(page.locator('#status')).to_contain_text('перезапуска')
    state.update(stage='idle', phase='confirmed', canUpdate=True, firmware='2.6.0',
                 running=dict(build='1122334455667788', address=1638400, state='valid'))
    page.evaluate('refresh()')
    page.evaluate('refresh()')
    expect(page.locator('#commit')).to_be_enabled(timeout=12000)
    expect(page.locator('#clock')).to_contain_text('01:')
    expect(page.frame_locator('#frame').locator('#status')).not_to_have_text('Нет связи')
    assert page.locator('#result').bounding_box()['y'] < page.locator('#commit').bounding_box()['y']
    page.screenshot(path=out/'trial.png', full_page=True)
    page.click('#discard')
    expect(page.locator('#result')).to_contain_text('Сохранена прежняя')
    assert posts[-3:] == ['/api/ota/firmware', '/api/ota/ui', '/api/ota/ui/cancel']
    assert not entered()
    state.update(firmware='2.7.0', running=dict(build='1234', address=65536, state='valid'))
    page.click('[data-mode=firmware]')
    page.evaluate('refresh()')
    page.set_input_files('#files', dict(name='firmware.bin', mimeType='application/octet-stream', buffer=firmware))
    expect(page.locator('#summary')).to_contain_text('Понижение версии')
    page.fill('#token', key)
    page.click('#next')
    page.click('#accept')
    expect(page.locator('#status')).to_contain_text('перезапуска')
    offline = True
    page.evaluate('waiting.start -= 241000')
    expect(page.locator('#result')).to_contain_text('4 минуты')
    assert not entered()
    assert key not in page.evaluate('JSON.stringify(localStorage)')
    assert not errors, errors
    browser.close()
    print('PASS recovery, standalone root, mobile sizes, access, confirmation, firmware, trial, switch, restore')
