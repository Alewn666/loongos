/* ============================================================================
 * rust/sched.rs —— 单核五态调度器 + 每 CPU 运行队列（对照基线 rust/baseline/sched.c）
 * 结构体布局与 sched.h 逐字段一致；所有槽位访问走切片边界检查。
 * ==========================================================================*/
#![allow(dead_code)]

use core::ffi::c_int;

pub const S_FREE: u32 = 0;
pub const S_RUNNABLE: u32 = 1;
pub const S_RUNNING: u32 = 2;
pub const S_SLEEPING: u32 = 3;
pub const S_ZOMBIE: u32 = 4;
pub const SCHED_NPROC: usize = 8;
pub const SCHED_SLICE: u32 = 10;
pub const SCHED_MAX_CPU: usize = 4;
pub const SCHED_LB_IMBALANCE: u32 = 2;

#[repr(C)]
#[derive(Clone, Copy)]
pub struct SchedEnt {
    pub pid: u32,
    pub state: u32,
    pub slice: u32,
    pub ticks_run: u32,
    pub switches: u32,
}
impl SchedEnt {
    const ZERO: Self = Self { pid: 0, state: 0, slice: 0, ticks_run: 0, switches: 0 };
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Scheduler {
    pub ent: [SchedEnt; SCHED_NPROC],
    pub current: u32,
    pub next_slot: u32,
    pub ctx_switches: u32,
    pub slice_expires: u32,
    pub yields: u32,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct SchedMq {
    pub ncpu: u32,
    pub rq: [Scheduler; SCHED_MAX_CPU],
    pub migrations: u32,
    pub balances: u32,
}

unsafe fn sched_mut(s: *mut Scheduler) -> &'static mut Scheduler { &mut *s }
unsafe fn sched_ro(s: *const Scheduler) -> &'static Scheduler { &*s }
unsafe fn mq_mut(m: *mut SchedMq) -> &'static mut SchedMq { &mut *m }
unsafe fn mq_ro(m: *const SchedMq) -> &'static SchedMq { &*m }

#[no_mangle]
pub extern "C" fn sched_init(s: *mut Scheduler) {
    if s.is_null() { return; }
    unsafe { core::ptr::write_bytes(s as *mut u8, 0, core::mem::size_of::<Scheduler>()); }
}

#[no_mangle]
pub extern "C" fn sched_find(s: *mut Scheduler, pid: u32) -> *mut SchedEnt {
    if s.is_null() || pid == 0 { return core::ptr::null_mut(); }
    unsafe {
        let x = sched_mut(s);
        for i in 0..SCHED_NPROC {
            if x.ent[i].state != S_FREE && x.ent[i].pid == pid {
                return &mut x.ent[i] as *mut SchedEnt;
            }
        }
    }
    core::ptr::null_mut()
}

#[no_mangle]
pub extern "C" fn sched_add(s: *mut Scheduler, pid: u32) -> c_int {
    if s.is_null() || pid == 0 { return -1; }
    if !sched_find(s, pid).is_null() { return -1; }
    unsafe {
        let x = sched_mut(s);
        for i in 0..SCHED_NPROC {
            if x.ent[i].state == S_FREE {
                x.ent[i].pid = pid;
                x.ent[i].state = S_RUNNABLE;
                x.ent[i].slice = SCHED_SLICE;
                x.ent[i].ticks_run = 0;
                x.ent[i].switches = 0;
                return i as c_int;
            }
        }
    }
    -1
}

#[no_mangle]
pub extern "C" fn sched_remove(s: *mut Scheduler, pid: u32) -> c_int {
    let e = sched_find(s, pid);
    if e.is_null() { return -1; }
    unsafe {
        let x = sched_mut(s);
        if x.current == pid { x.current = 0; }
        (*e).state = S_FREE;
        (*e).pid = 0;
    }
    0
}

#[no_mangle]
pub extern "C" fn sched_set_state(s: *mut Scheduler, pid: u32, st: u32) -> c_int {
    let e = sched_find(s, pid);
    if e.is_null() { return -1; }
    unsafe {
        if st == S_FREE || st > S_ZOMBIE || (*e).state == S_ZOMBIE { return -1; }
        (*e).state = st;
    }
    0
}

#[no_mangle]
pub extern "C" fn sched_pick_next(s: *mut Scheduler) -> *mut SchedEnt {
    if s.is_null() { return core::ptr::null_mut(); }
    unsafe {
        let x = sched_mut(s);
        for k in 0..SCHED_NPROC {
            let i = ((x.next_slot as usize) + k) % SCHED_NPROC;
            if x.ent[i].state == S_RUNNABLE {
                x.next_slot = ((i + 1) % SCHED_NPROC) as u32;
                return &mut x.ent[i] as *mut SchedEnt;
            }
        }
    }
    core::ptr::null_mut()
}

#[no_mangle]
pub extern "C" fn sched_tick(s: *mut Scheduler) -> c_int {
    if s.is_null() { return -1; }
    let cur = unsafe { sched_ro(s).current };
    if cur == 0 { return -1; }
    let e = sched_find(s, cur);
    if e.is_null() || unsafe { (*e).state } != S_RUNNING { return -1; }
    unsafe {
        let x = sched_mut(s);
        for i in 0..SCHED_NPROC {
            let ent = &mut x.ent[i];
            if ent.state != S_FREE && ent.pid == cur {
                ent.ticks_run += 1;
                if ent.slice > 0 { ent.slice -= 1; }
                if ent.slice == 0 {
                    ent.slice = SCHED_SLICE;
                    x.slice_expires += 1;
                    return 1;
                }
                break;
            }
        }
    }
    0
}

#[no_mangle]
pub extern "C" fn sched_yield(s: *mut Scheduler) -> u32 {
    if s.is_null() { return 0; }
    let cur_pid = unsafe { sched_ro(s).current };
    if cur_pid == 0 { return 0; }
    let cur = sched_find(s, cur_pid);
    if cur.is_null() || unsafe { (*cur).state } != S_RUNNING { return 0; }
    let slot = unsafe {
        let base = sched_mut(s).ent.as_mut_ptr() as usize;
        ((cur as usize) - base) / core::mem::size_of::<SchedEnt>()
    };
    unsafe {
        let x = sched_mut(s);
        x.ent[slot].state = S_RUNNABLE;
        x.yields += 1;
        x.next_slot = ((slot + 1) % SCHED_NPROC) as u32;
        let nxt = sched_pick_next(s);
        if nxt.is_null() || nxt == cur {
            x.ent[slot].state = S_RUNNING;
            x.current = cur_pid;
            return 0;
        }
        x.ctx_switches += 1;
        (*nxt).state = S_RUNNING;
        (*nxt).switches += 1;
        x.current = (*nxt).pid;
        return (*nxt).pid;
    }
}

fn mq_valid_cpu(mq: *const SchedMq, cpu: u32) -> bool {
    !mq.is_null() && cpu < unsafe { mq_ro(mq).ncpu } && unsafe { mq_ro(mq).ncpu } <= SCHED_MAX_CPU as u32
}

#[no_mangle]
pub extern "C" fn sched_mq_init(mq: *mut SchedMq, ncpu: u32) {
    if mq.is_null() { return; }
    unsafe { core::ptr::write_bytes(mq as *mut u8, 0, core::mem::size_of::<SchedMq>()); }
    let mut n = ncpu;
    if n == 0 || n > SCHED_MAX_CPU as u32 { n = 1; }
    unsafe {
        mq_mut(mq).ncpu = n;
        for c in 0..n as usize { sched_init(&mut mq_mut(mq).rq[c] as *mut Scheduler); }
    }
}

#[no_mangle]
pub extern "C" fn sched_mq_add(mq: *mut SchedMq, cpu: u32, pid: u32) -> c_int {
    if !mq_valid_cpu(mq, cpu) || pid == 0 { return -1; }
    if !sched_mq_find(mq, pid).is_null() { return -1; }
    unsafe { sched_add(&mut mq_mut(mq).rq[cpu as usize] as *mut Scheduler, pid) }
}

#[no_mangle]
pub extern "C" fn sched_mq_remove(mq: *mut SchedMq, pid: u32) -> c_int {
    if mq.is_null() { return -1; }
    unsafe {
        let n = mq_ro(mq).ncpu as usize;
        for c in 0..n {
            if sched_remove(&mut mq_mut(mq).rq[c] as *mut Scheduler, pid) == 0 { return 0; }
        }
    }
    -1
}

#[no_mangle]
pub extern "C" fn sched_mq_set_state(mq: *mut SchedMq, pid: u32, st: u32) -> c_int {
    if mq.is_null() { return -1; }
    unsafe {
        let n = mq_ro(mq).ncpu as usize;
        for c in 0..n {
            let rq = &mut mq_mut(mq).rq[c] as *mut Scheduler;
            if !sched_find(rq, pid).is_null() { return sched_set_state(rq, pid, st); }
        }
    }
    -1
}

#[no_mangle]
pub extern "C" fn sched_mq_find(mq: *mut SchedMq, pid: u32) -> *mut SchedEnt {
    if mq.is_null() || pid == 0 { return core::ptr::null_mut(); }
    unsafe {
        let n = mq_ro(mq).ncpu as usize;
        for c in 0..n {
            let e = sched_find(&mut mq_mut(mq).rq[c] as *mut Scheduler, pid);
            if !e.is_null() { return e; }
        }
    }
    core::ptr::null_mut()
}

#[no_mangle]
pub extern "C" fn sched_mq_cpu_of(mq: *mut SchedMq, pid: u32) -> c_int {
    if mq.is_null() || pid == 0 { return -1; }
    unsafe {
        let n = mq_ro(mq).ncpu as usize;
        for c in 0..n {
            if !sched_find(&mut mq_mut(mq).rq[c] as *mut Scheduler, pid).is_null() {
                return c as c_int;
            }
        }
    }
    -1
}

#[no_mangle]
pub extern "C" fn sched_mq_load(mq: *mut SchedMq, cpu: u32) -> u32 {
    if !mq_valid_cpu(mq, cpu) { return 0; }
    unsafe {
        mq_ro(mq).rq[cpu as usize].ent.iter()
            .filter(|e| e.state == S_RUNNABLE || e.state == S_RUNNING)
            .count() as u32
    }
}

#[no_mangle]
pub extern "C" fn sched_mq_place(mq: *mut SchedMq, pid: u32) -> c_int {
    if mq.is_null() || pid == 0 || !sched_mq_find(mq, pid).is_null() { return -1; }
    unsafe {
        let n = mq_ro(mq).ncpu as usize;
        let mut best = 0usize;
        for c in 1..n {
            if sched_mq_load(mq, c as u32) < sched_mq_load(mq, best as u32) { best = c; }
        }
        if sched_mq_add(mq, best as u32, pid) < 0 { -1 } else { best as c_int }
    }
}

#[no_mangle]
pub extern "C" fn sched_mq_migrate(mq: *mut SchedMq, pid: u32, dst: u32) -> c_int {
    if !mq_valid_cpu(mq, dst) || pid == 0 { return -1; }
    let src = sched_mq_cpu_of(mq, pid);
    if src < 0 { return -1; }
    let e = unsafe {
        sched_find(&mut mq_mut(mq).rq[src as usize] as *mut Scheduler, pid)
    };
    if e.is_null() || unsafe { (*e).state } == S_RUNNING { return -1; }
    if src as u32 == dst { return 0; }
    unsafe {
        let dq = &mut mq_mut(mq).rq[dst as usize];
        for i in 0..SCHED_NPROC {
            if dq.ent[i].state != S_FREE { continue; }
            dq.ent[i] = *e;
            *e = SchedEnt::ZERO;
            mq_mut(mq).migrations += 1;
            return 0;
        }
    }
    -1
}

#[no_mangle]
pub extern "C" fn sched_mq_balance(mq: *mut SchedMq) -> c_int {
    if mq.is_null() || unsafe { mq_ro(mq).ncpu } < 2 { return 0; }
    unsafe { mq_mut(mq).balances += 1; }
    let n = unsafe { mq_ro(mq).ncpu as usize };
    let mut maxc = 0usize;
    let mut minc = 0usize;
    for c in 1..n {
        if sched_mq_load(mq, c as u32) > sched_mq_load(mq, maxc as u32) { maxc = c; }
        if sched_mq_load(mq, c as u32) < sched_mq_load(mq, minc as u32) { minc = c; }
    }
    if maxc == minc || sched_mq_load(mq, maxc as u32) - sched_mq_load(mq, minc as u32) < SCHED_LB_IMBALANCE {
        return 0;
    }
    unsafe {
        let sq = &mut mq_mut(mq).rq[maxc];
        let start = sq.next_slot as usize;
        for k in 0..SCHED_NPROC {
            let i = (start + k) % SCHED_NPROC;
            if sq.ent[i].state == S_RUNNABLE &&
               sched_mq_migrate(mq, sq.ent[i].pid, minc as u32) == 0 {
                return 1;
            }
        }
    }
    0
}

#[no_mangle]
pub extern "C" fn sched_mq_pick_next(mq: *mut SchedMq, cpu: u32) -> *mut SchedEnt {
    if !mq_valid_cpu(mq, cpu) { return core::ptr::null_mut(); }
    unsafe { sched_pick_next(&mut mq_mut(mq).rq[cpu as usize] as *mut Scheduler) }
}

#[no_mangle]
pub extern "C" fn sched_mq_tick(mq: *mut SchedMq, cpu: u32) -> c_int {
    if !mq_valid_cpu(mq, cpu) { return -1; }
    unsafe { sched_tick(&mut mq_mut(mq).rq[cpu as usize] as *mut Scheduler) }
}

#[no_mangle]
pub extern "C" fn sched_mq_yield(mq: *mut SchedMq, cpu: u32) -> u32 {
    if !mq_valid_cpu(mq, cpu) { return 0; }
    unsafe { sched_yield(&mut mq_mut(mq).rq[cpu as usize] as *mut Scheduler) }
}
