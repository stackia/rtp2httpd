#ifndef __SUPERVISOR_H__
#define __SUPERVISOR_H__

#define SUPERVISOR_WORKER_ID (-1)

/**
 * Run the supervisor process
 *
 * Forks the configured number of workers and keeps them running: exited
 * workers are restarted within a rate limit, and failed forks are retried with
 * backoff. SIGHUP reloads the configuration, SIGUSR1 restarts all workers,
 * SIGUSR2 reloads external M3U/EPG, and SIGTERM/SIGINT stop them and return.
 *
 * @return 0 on success, non-zero on error
 */
int supervisor_run(void);

#endif /* __SUPERVISOR_H__ */
