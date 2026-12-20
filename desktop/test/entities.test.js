'use strict';

const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');

const { EntityRuntime } = require('../entities');

function fixture() {
  const root = fs.mkdtempSync(path.join(os.tmpdir(), 'neo-entity-test-'));
  const workspace = path.join(root, 'workspace');
  fs.mkdirSync(workspace, { recursive: true });
  const config = path.join(root, 'config.json5');
  fs.writeFileSync(config, '{}\n');
  const binary = path.join(root, 'fake-neo');
  fs.writeFileSync(binary, `#!/usr/bin/env node
const fs = require('node:fs');
const args = process.argv.slice(2);
const output = args[args.indexOf('-o') + 1];
const goal = args[args.length - 1].trim();
const emit = (name, extra = {}) => process.stderr.write(JSON.stringify({v:1,name,...extra}) + '\\n');
const wait = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

async function main() {
  fs.writeFileSync(output, JSON.stringify({plan:{plan_id:'plan-test-1',prompt_version:'goal-driven-v1',objective:'检查工作区',acceptance:['读取 README'],budget:{max_steps:3}},name:'demo_dag',steps:[
    {id:'inspect',type:'tool',tool:'read_file',args:{path:'README.md'},depends_on:[]},
    {id:'summarize',type:'llm',prompt:'总结检查结果',depends_on:['inspect']}
  ]}));
  emit('dag_materialized', {detail:'demo_dag'});
  emit('dag_step_start', {step:'inspect',step_type:'tool',tool:'read_file',ok:1,ms:0});
  if (goal.includes('approval')) {
    emit('tool_call', {detail:'write_file',ok:1,ms:0});
    process.stderr.write('neo: approve write write_file? [y/N] ');
    const answer = await new Promise((resolve) => process.stdin.once('data', resolve));
    process.stdin.pause();
    emit('tool_result', {detail:'write_file',ok:answer.toString().trim() === 'yes' ? 1 : 0,ms:12});
  } else {
    emit('tool_call', {detail:'read_file',ok:1,ms:0});
    await wait(goal.includes('slow') ? 500 : 25);
    emit('tool_result', {detail:'read_file',ok:1,ms:25});
  }
  if (goal.includes('fail')) {
    emit('dag_step_end', {step:'inspect',step_type:'tool',tool:'read_file',ok:0,ms:20});
    process.stderr.write('neo: fatal test failure\\n');
    process.exitCode = 2;
    return;
  }
  emit('dag_step_end', {step:'inspect',step_type:'tool',tool:'read_file',ok:1,ms:20});
  await wait(20);
  emit('dag_step_start', {step:'summarize',step_type:'llm',tool:'',ok:1,ms:0});
  await wait(20);
  emit('dag_step_end', {step:'summarize',step_type:'llm',tool:'',ok:1,ms:20});
  process.stdout.write('实体执行完成：README.md 状态正常。\\n');
}
main().catch((error) => { process.stderr.write(String(error) + '\\n'); process.exitCode = 1; });
`);
  fs.chmodSync(binary, 0o755);
  const events = [];
  const runtime = new EntityRuntime({
    repoRoot: root,
    neoPath: binary,
    configPath: config,
    env: { NEO_HOME: '' },
    emit: (event) => events.push(event),
  });
  return { root, workspace, runtime, events };
}

async function waitFor(predicate, timeout = 4000) {
  const started = Date.now();
  while (!predicate()) {
    if (Date.now() - started > timeout) throw new Error('timed out waiting for entity event');
    await new Promise((resolve) => setTimeout(resolve, 15));
  }
}

test('an entity materializes a DAG and records live node, capability, and result evidence', async (t) => {
  const { root, workspace, runtime, events } = fixture();
  t.after(() => { runtime.dispose(); fs.rmSync(root, { recursive: true, force: true }); });
  const initial = runtime.start({ workspace, goal: '检查工作区并给出结论' });
  assert.equal(initial.status, 'running');
  assert.equal(initial.run.nodes[0].id, '__plan__');
  await waitFor(() => runtime.list(workspace)[0] && runtime.list(workspace)[0].status === 'completed');

  const entity = runtime.get(workspace, initial.id);
  assert.equal(entity.status, 'completed');
  assert.equal(entity.run.dagName, 'demo_dag');
  assert.equal(entity.run.plan.planId, 'plan-test-1');
  assert.deepEqual(entity.run.plan.acceptance, ['读取 README']);
  assert.deepEqual(entity.run.nodes.map((node) => [node.id, node.status]), [
    ['__plan__', 'done'],
    ['inspect', 'done'],
    ['summarize', 'done'],
  ]);
  assert.equal(entity.run.nodes[1].activities[0].name, 'read_file');
  assert.equal(entity.run.nodes[1].activities[0].status, 'done');
  assert.match(entity.run.result, /实体执行完成/);
  assert.equal(events.some((event) => event.entity.run.nodes.some((node) => node.status === 'running')), true);

  const entityDir = path.join(workspace, '.neo', 'entities', entity.id);
  assert.equal(fs.existsSync(path.join(entityDir, 'runs', entity.currentRunId, 'dag.json')), true);
  assert.equal(fs.existsSync(path.join(entityDir, 'runs', entity.currentRunId, 'events.jsonl')), true);
  assert.equal(fs.existsSync(path.join(entityDir, 'runs', entity.currentRunId, 'nodes.jsonl')), true);
  assert.equal(fs.existsSync(path.join(entityDir, 'runs', entity.currentRunId, 'result.md')), true);

  const reloaded = new EntityRuntime({ repoRoot: root, neoPath: '', configPath: '', env: {} });
  assert.equal(reloaded.get(workspace, entity.id).status, 'completed');
  assert.equal(reloaded.list(workspace)[0].completedCount, 3);
});

test('approval requests pause the entity until the desktop answer arrives', async (t) => {
  const { root, workspace, runtime } = fixture();
  t.after(() => { runtime.dispose(); fs.rmSync(root, { recursive: true, force: true }); });
  const initial = runtime.start({ workspace, goal: 'approval goal' });
  await waitFor(() => runtime.get(workspace, initial.id).status === 'waiting');
  const waiting = runtime.get(workspace, initial.id);
  assert.match(waiting.pendingApproval.prompt, /write_file/);
  assert.equal(waiting.run.nodes.find((node) => node.id === 'inspect').status, 'waiting');

  runtime.respondApproval(workspace, initial.id, true);
  await waitFor(() => runtime.get(workspace, initial.id).status === 'completed');
  const completed = runtime.get(workspace, initial.id);
  assert.equal(completed.pendingApproval, null);
  assert.equal(completed.run.events.some((event) => event.type === 'approval.resolved'), true);
});

test('failed Neo runs leave an inspectable failed node and error', async (t) => {
  const { root, workspace, runtime } = fixture();
  t.after(() => { runtime.dispose(); fs.rmSync(root, { recursive: true, force: true }); });
  const initial = runtime.start({ workspace, goal: 'fail this run' });
  await waitFor(() => runtime.get(workspace, initial.id).status === 'failed');
  const failed = runtime.get(workspace, initial.id);
  assert.equal(failed.run.nodes.find((node) => node.id === 'inspect').status, 'failed');
  assert.match(failed.run.error, /fatal test failure/);
  assert.equal(failed.run.nodes.find((node) => node.id === 'summarize').status, 'skipped');
});

test('a running entity can pause and resume its Neo process group', async (t) => {
  if (process.platform === 'win32') {
    t.skip('SIGSTOP / SIGCONT are not available on Windows');
    return;
  }
  const { root, workspace, runtime } = fixture();
  t.after(() => { runtime.dispose(); fs.rmSync(root, { recursive: true, force: true }); });
  const initial = runtime.start({ workspace, goal: 'slow run' });
  await waitFor(() => {
    const current = runtime.get(workspace, initial.id);
    return current.run && current.run.nodes.some((node) => node.id === 'inspect' && node.status === 'running');
  });
  const paused = runtime.pause(workspace, initial.id);
  assert.equal(paused.status, 'paused');
  await new Promise((resolve) => setTimeout(resolve, 35));
  assert.equal(runtime.get(workspace, initial.id).status, 'paused');
  runtime.resume(workspace, initial.id);
  assert.equal(runtime.get(workspace, initial.id).status, 'running');
  await waitFor(() => runtime.get(workspace, initial.id).status === 'completed');
  const finished = runtime.get(workspace, initial.id);
  assert.equal(finished.run.events.some((event) => event.type === 'entity.paused'), true);
  assert.equal(finished.run.events.some((event) => event.type === 'entity.resumed'), true);
});
