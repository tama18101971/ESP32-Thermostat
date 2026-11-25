from playwright.sync_api import sync_playwright
from pathlib import Path
with sync_playwright() as p:
 b=p.chromium.launch(executable_path='/usr/bin/chromium',args=['--no-sandbox','--allow-file-access-from-files'])
 for width in [320,390,1440]:
  pg=b.new_page(viewport={'width':width,'height':900}); errors=[];pg.on('pageerror',lambda e:errors.append(str(e)))
  pg.set_content(Path(__file__).resolve().parents[1].joinpath('design/Aura-Orbit-5.3.html').read_text());pg.wait_for_timeout(150)
  for name in ['home','climate','graph','history','schedule','sensors','system']:
   pg.evaluate('(n)=>go5(n)',name); assert pg.evaluate('document.documentElement.scrollWidth<=innerWidth'),(width,name)
  assert pg.locator('#wifiDetails5').count()==1
  pg.locator('#wifiDetails5 > summary').click();assert not pg.locator('#wifiEdit53').evaluate('(e)=>e.open');assert not pg.locator('#wifiform5').is_visible()
  pg.locator('#wifiEdit53 > summary').click();assert pg.locator('#wifiform5').is_visible()
  pg.locator('#mqttDetails5 > summary').click();assert not pg.locator('#mqttform5').is_visible()
  pg.locator('#mqttEdit53 > summary').click();assert pg.locator('#mqttform5').is_visible()
  assert pg.locator('#page5').get_by_text('ESP32-C3',exact=True).count()==1
  if width==390:
   pg.locator('#authDetails53 > summary').click();pg.locator('#authBtn53').click();assert pg.evaluate('!auth53');pg.locator('#authBtn53').click();pg.fill('#key53','wrong');pg.click('#ok53');assert '401' in pg.locator('#modalError53').inner_text();pg.fill('#key53','0000000000000000');pg.click('#ok53');assert pg.evaluate('auth53');pg.wait_for_timeout(100)
   pg.locator('#maintenance53 > summary').click();pg.click('#ap53');pg.click('#ok53');pg.wait_for_timeout(450);assert pg.locator('#modal53').get_by_text('DEMO-ONLY',exact=True).is_visible();pg.click('#ok53');pg.wait_for_timeout(100)
   pg.click('#ota53');pg.click('#ok53');pg.wait_for_timeout(100);assert pg.evaluate('data.otaLocked');assert pg.locator('#otaFile53').is_visible();pg.click('#ok53');assert 'Выберите' in pg.locator('#modalError53').inner_text();pg.click('#cancel53');pg.wait_for_timeout(100);pg.click('#release53');pg.click('#ok53');pg.wait_for_timeout(450);assert pg.evaluate('!data.otaLocked');pg.wait_for_timeout(100)
   pg.click('#ota53');pg.click('#ok53');pg.wait_for_timeout(100);pg.locator('#otaFile53').set_input_files({'name':'test.bin','mimeType':'application/octet-stream','buffer':b'\x00'*300000});pg.click('#ok53');pg.wait_for_timeout(2500);assert pg.evaluate('!data.otaLocked');assert 'OTA завершена' in pg.locator('#page5').inner_text()
   pg.click('#reboot53');pg.click('#ok53');pg.wait_for_timeout(1900);assert 'Перезагрузка смоделирована' in pg.locator('#page5').inner_text()
   pg.click('#factory53');pg.click('#ok53');pg.fill('#factoryWord53','СБРОС');pg.click('#ok53');pg.wait_for_timeout(1900);assert pg.evaluate('!auth53');assert 'Сброс смоделирован' in pg.locator('#page5').inner_text()
  assert not errors,errors
  print('PASS',width,flush=True);pg.close()
 b.close()
