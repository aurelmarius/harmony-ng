// Legacy web UI, Home Assistant commands (the "ha" transport, API.md 3.11):
// - the inventory keeps a command's entityId, action and unavailable mark (they were dropped,
//   so the studio showed no entity), with no infrared fields
// - a combined device's "ha" command keeps them too; its IR command is unchanged
// - a rename sends the new name only; a combined device's new command names its entity and action
// Runs in Node with a stand-in DOM and a stubbed fetch: no browser, no Hub.
import assert from 'node:assert/strict';
import { installFakeDom, allowJsonImports, makeChecker } from './webui_fake_dom.mjs';

installFakeDom();
await allowJsonImports();
const quietWarn = console.warn;
console.warn = () => {};

const calls = [];
const INVENTORY = { devices: [
  { id: '10', name: 'Home Assistant', type: 'HomeAssistant', commands: [
    { name: 'Hall: Toggle', transport: 'ha', entityId: 'light.hall', action: 'toggle' },
    { name: 'Old: On', transport: 'ha', entityId: 'switch.old', action: 'turn_on', unavailable: true }] },
  { id: '11', name: 'Living', type: 'Combined', transports: ['ir', 'ha'], commands: [
    { name: 'PowerToggle', transport: 'ir', keyCode: '0000 006D', raw: '0000 006D' },
    { name: 'Lights', transport: 'ha', entityId: 'light.living', action: 'toggle' }] }] };
globalThis.fetch = async (url, opts = {}) => {
  const path = String(url).replace(/^https?:\/\/[^/]+/, '');
  calls.push({ path, body: opts.body });
  const r = path.startsWith('/api/inventory') ? INVENTORY : { ok: true };
  return new Response(JSON.stringify(r), { status: 200 });
};

const t = makeChecker('Web UI Home Assistant commands: inventory fields and saves');
const { HarmonyClient } = await import('../android-app/src/api.js');

await t.check('the Home Assistant device keeps entity, action and the unavailable mark', async () => {
  const inv = await new HarmonyClient().getInventory();
  const cmds = inv.devices.find(d => d.id === '10').commands;
  const hall = cmds.find(c => c.name === 'Hall: Toggle');
  assert.equal(hall.transport, 'ha');
  assert.equal(hall.entityId, 'light.hall');
  assert.equal(hall.action, 'toggle');
  assert.equal(hall.unavailable, undefined);
  assert.equal('repeats' in hall, false, JSON.stringify(hall));
  assert.equal(cmds.find(c => c.name === 'Old: On').unavailable, true);
});

await t.check('a combined device keeps its ha command and its IR command', async () => {
  const inv = await new HarmonyClient().getInventory();
  const cmds = inv.devices.find(d => d.id === '11').commands;
  const lights = cmds.find(c => c.name === 'Lights');
  assert.equal(lights.transport, 'ha');
  assert.equal(lights.entityId, 'light.living');
  const ir = cmds.find(c => c.name === 'PowerToggle');
  assert.equal(ir.transport, 'ir');
  assert.equal(ir.entityId, undefined);
  assert.equal(ir.repeats, 3);
});

await t.check('a rename sends the name only; a new command its entity and action', async () => {
  const client = new HarmonyClient();
  calls.length = 0;
  await client.saveHaCommand({ deviceId: '10', name: 'Hallway', oldName: 'Hall: Toggle' });
  await client.saveHaCommand({ deviceId: '11', name: 'Living on', entityId: 'light.living', action: 'turn_on' });
  const saves = calls.filter(c => c.path.startsWith('/api/command-save')).map(c => JSON.parse(c.body));
  assert.deepEqual(saves[0], { deviceId: '10', name: 'Hallway', oldName: 'Hall: Toggle' });
  assert.deepEqual(saves[1], { deviceId: '11', name: 'Living on', transport: 'ha', entityId: 'light.living', action: 'turn_on' });
});

console.warn = quietWarn;
t.finish();
