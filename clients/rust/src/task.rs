//! Runs blocking work on background threads and exposes it as a future.

use std::collections::VecDeque;
use std::future::Future;
use std::pin::Pin;
use std::sync::{Arc, Condvar, Mutex};
use std::task::{Context, Poll, Waker};
use std::time::Duration;

const MAX_THREADS: usize = 64;
const IDLE: Duration = Duration::from_secs(10);

type Job = Box<dyn FnOnce() + Send>;

struct Workers {
    jobs: VecDeque<Job>,
    threads: usize,
    idle: usize,
}

static WORKERS: Mutex<Workers> = Mutex::new(Workers { jobs: VecDeque::new(), threads: 0, idle: 0 });
static WORK: Condvar = Condvar::new();

fn spawn(job: Job) {
    let mut workers = WORKERS.lock().unwrap();
    workers.jobs.push_back(job);
    if workers.idle >= workers.jobs.len() {
        WORK.notify_one();
    } else if workers.threads < MAX_THREADS {
        workers.threads += 1;
        drop(workers);
        let started = std::thread::Builder::new().name("aster-client".into()).spawn(work);
        if started.is_err() {
            // No more threads to be had. Without any, do the work here.
            let mut workers = WORKERS.lock().unwrap();
            workers.threads -= 1;
            if workers.threads == 0 {
                if let Some(job) = workers.jobs.pop_front() {
                    drop(workers);
                    job();
                }
            }
        }
    }
}

fn work() {
    let mut workers = WORKERS.lock().unwrap();
    loop {
        if let Some(job) = workers.jobs.pop_front() {
            drop(workers);
            job();
            workers = WORKERS.lock().unwrap();
            continue;
        }
        workers.idle += 1;
        let (guard, wait) = WORK.wait_timeout(workers, IDLE).unwrap();
        workers = guard;
        workers.idle -= 1;
        if wait.timed_out() && workers.jobs.is_empty() {
            workers.threads -= 1;
            return;
        }
    }
}

enum State<T> {
    Waiting(Option<Waker>),
    Done(T),
    Taken,
}

pub struct Task<T> {
    job: Option<Box<dyn FnOnce() -> T + Send>>,
    state: Arc<Mutex<State<T>>>,
}

impl<T> Task<T> {
    pub fn new(job: impl FnOnce() -> T + Send + 'static) -> Self {
        Self { job: Some(Box::new(job)), state: Arc::new(Mutex::new(State::Waiting(None))) }
    }
}

impl<T: Send + 'static> Future for Task<T> {
    type Output = T;

    fn poll(mut self: Pin<&mut Self>, context: &mut Context<'_>) -> Poll<T> {
        if let Some(job) = self.job.take() {
            *self.state.lock().unwrap() = State::Waiting(Some(context.waker().clone()));
            let state = self.state.clone();
            spawn(Box::new(move || {
                let result = job();
                let before = std::mem::replace(&mut *state.lock().unwrap(), State::Done(result));
                if let State::Waiting(Some(waker)) = before {
                    waker.wake();
                }
            }));
            return Poll::Pending;
        }
        let mut state = self.state.lock().unwrap();
        match std::mem::replace(&mut *state, State::Taken) {
            State::Done(result) => Poll::Ready(result),
            State::Waiting(_) => {
                *state = State::Waiting(Some(context.waker().clone()));
                Poll::Pending
            }
            State::Taken => panic!("polled after completion"),
        }
    }
}
