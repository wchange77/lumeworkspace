/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_CLI_H
#define LUME_ML_CLI_H

/* Each entry point gets the arguments that follow its mode flag and returns the process exit
 * status: 0 success, 1 failure, 2 usage error, 3 refused (unpaired host, certificate mismatch,
 * consent denied). */

/* selftest.c: offline self-test against the mock backend (no network). */
int lume_ml_run_self_test(void);

/* cli_pair.c: lume-moonlight --pair / --forget (GameStream pairing with a Sunshine or Apollo host). */
int lume_ml_cli_pair(int argc, char **argv);
int lume_ml_cli_forget(int argc, char **argv);

/* runtime.c: lume-moonlight --run (one live session: consent, launch, stream, input, evict). */
int lume_ml_cli_run(int argc, char **argv);

#endif /* LUME_ML_CLI_H */
