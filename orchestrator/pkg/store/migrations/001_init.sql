create table if not exists runs (
  id             text primary key,
  suite          text not null,
  planner        text not null,
  planner_digest text not null,
  config         jsonb not null,
  engine_version text not null,
  status         text not null,           -- pending, running, done, partial, failed
  label          text not null default '',
  n_tasks        int  not null default 0,
  n_done         int  not null default 0,
  n_cached       int  not null default 0,
  n_failed       int  not null default 0,
  aggregate      jsonb,
  created_at     timestamptz not null default now(),
  finished_at    timestamptz
);

create table if not exists tasks (
  id          text primary key,           -- run_id/scenario_id
  run_id      text not null references runs(id) on delete cascade,
  scenario_id text not null,
  pack_hash   text not null,
  cache_key   text not null,
  state       text not null,              -- queued, done, cached, failed, quarantined
  attempts    int  not null default 0,
  updated_at  timestamptz not null default now()
);
create index if not exists tasks_run on tasks(run_id);

create table if not exists results (
  task_id       text primary key,         -- idempotency key
  run_id        text not null,
  scenario_id   text not null,
  category      text not null,
  metrics       jsonb not null,
  fingerprint   text not null,
  fault         text not null default '',
  trace_key     text not null default '',
  latency_ticks jsonb,
  wall_seconds  double precision not null default 0,
  worker        text not null default '',
  cached        boolean not null default false,
  created_at    timestamptz not null default now()
);
create index if not exists results_run on results(run_id);

create table if not exists result_cache (
  cache_key     text primary key,
  scenario_id   text not null,
  category      text not null,
  metrics       jsonb not null,
  fingerprint   text not null,
  fault         text not null default '',
  trace_key     text not null default '',
  latency_ticks jsonb,
  created_at    timestamptz not null default now()
);

create table if not exists alerts (
  id         bigserial primary key,
  kind       text not null,               -- determinism_mismatch, pack_quarantined, ...
  run_id     text not null default '',
  task_id    text not null default '',
  detail     jsonb not null,
  created_at timestamptz not null default now()
);

create table if not exists quarantine (
  pack_hash   text primary key,
  scenario_id text not null,
  reason      text not null,
  created_at  timestamptz not null default now()
);

create table if not exists comparisons (
  id         text primary key,
  run_a      text not null,
  run_b      text not null,
  report     jsonb not null,
  created_at timestamptz not null default now()
);
