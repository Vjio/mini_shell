// SPDX-License-Identifier: BSD-3-Clause

#include <sys/types.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#include "cmd.h"
#include "utils.h"

#define READ		0
#define WRITE		1

/**
 * Internal change-directory command.
 */
static bool shell_cd(word_t *dir)
{
	int ret = -1;

	if (dir != NULL)
		ret = chdir(dir->string);

	return ret;
}

/**
 * Parse a simple command (internal, environment variable assignment,
 * external command).
 */
static int parse_simple(simple_command_t *s, int level, command_t *father)
{
	/* Sanity checks. */
	if (s == NULL)
		return SHELL_EXIT;

	char *command = get_word(s->verb);

	// check for builtin commands (exit, quit, cd)
	if (strcmp(command, "exit") == 0 || strcmp(command, "quit") == 0) {
		free(command);
		return SHELL_EXIT;

	} else if (strcmp(command, "cd") == 0) {
		// save current fd
		// so that we can overwrite them for redirections
		int savedStdout = dup(STDOUT_FILENO);
		int savedStderr = dup(STDERR_FILENO);

		// check if we have been given a redicrect for each one
		// s->out/err/in only points to their name, not the actual fd
		// i will not implement redirection for in, seems useless
		if (s->out) {
			// parser.h has flags for append or truncate which we will use
			int mode = (s->io_flags & IO_OUT_APPEND) ? O_APPEND : O_TRUNC;
			int out_fd = open(s->out->string, O_WRONLY | O_CREAT | FD_CLOEXEC | mode, 0644);

			dup2(out_fd, STDOUT_FILENO);
			close(out_fd);
		}

		if (s->err) {
			int mode = (s->io_flags & IO_ERR_APPEND) ? O_APPEND : O_TRUNC;
			int err_fd = open(s->err->string, O_WRONLY | O_CREAT | FD_CLOEXEC | mode, 0644);

			dup2(err_fd, STDERR_FILENO);
			close(err_fd);
		}

		int ret = shell_cd(s->params);

		// restore fds
		dup2(savedStdout, STDOUT_FILENO);
		dup2(savedStderr, STDERR_FILENO);

		// cleanup
		close(savedStdout);
		close(savedStderr);

		free(command);
		return ret;

	} else if (s->verb->next_part != NULL && strcmp(s->verb->next_part->string, "=") == 0) {
		// assign env variable
		char *envVal = get_word(s->verb->next_part->next_part);

		int ret = setenv(s->verb->string, envVal, 1);

		free(envVal);
		free(command);
		return ret;
	}

	/* If external command:
	 *   1. Fork new process
	 *     2c. Perform redirections in child
	 *     3c. Load executable in child
	 *   2. Wait for child
	 *   3. Return exit status
	 */

	free(command);
	int pid = fork();

	// child process
	if (pid == 0) {
		// redirections

		// input file
		if (s->in) {
			char *in = get_word(s->in);
			int in_fd = open(in, O_RDONLY);

			if (in_fd != -1)
				dup2(in_fd, STDIN_FILENO);

			close(in_fd);
			free(in);
		}

		// output file
		if (s->out) {
			char *out = get_word(s->out);
			int mode = (s->io_flags & IO_OUT_APPEND) ? O_APPEND : O_TRUNC;
			int out_fd = open(out, O_WRONLY | O_CREAT | FD_CLOEXEC | mode, 0644);

			if (out_fd != -1)
				dup2(out_fd, STDOUT_FILENO);

			close(out_fd);
			free(out);

			// &> case, err and out go to the same file
			if (s->err && strcmp(s->out->string, s->err->string) == 0) {
				dup2(STDOUT_FILENO, STDERR_FILENO);
				// skip opening the err file again
				goto done_redirect;
			}
		}

		// err file
		if (s->err) {
			char *err = get_word(s->err);
			int mode = (s->io_flags & IO_ERR_APPEND) ? O_APPEND : O_TRUNC;
			int err_fd = open(err, O_WRONLY | O_CREAT | FD_CLOEXEC | mode, 0644);

			if (err_fd != -1)
				dup2(err_fd, STDERR_FILENO);

			close(err_fd);
			free(err);
		}

done_redirect:
		;
		// load exec
		int argc = 0;
		char **argv = get_argv(s, &argc);

		execvp(s->verb->string, argv);

		// execvp only returns if something fails
		fprintf(stderr, "Execution failed for '%s'\n", argv[0]);

		for (int i = 0; i < argc; i++)
			free(argv[i]);
		free(argv);

		_exit(EXIT_FAILURE);
	}

	// parent process
	int status = 0;

	waitpid(pid, &status, 0);

	return WEXITSTATUS(status);
}

/**
 * Process two commands in parallel, by creating two children.
 */
static bool run_in_parallel(command_t *cmd1, command_t *cmd2, int level,
		command_t *father)
{
	/* Executes cmd1 and cmd2 simultaneously. */
	int ret;
	int pid1, pid2;

	// first child process
	pid1 = fork();
	if (pid1 == 0) {
		ret = parse_command(cmd1, level + 1, father);
		exit(ret);
	}

	// second child process
	pid2 = fork();
	if (pid2 == 0) {
		ret = parse_command(cmd2, level + 1, father);
		exit(ret);
	}

	// parent process
	int status1, status2;

	// wait for children to end
	waitpid(pid1, &status1, 0);
	waitpid(pid2, &status2, 0);

	if (WIFEXITED(status2))
		return WEXITSTATUS(status2);

	return SHELL_EXIT;
}

/**
 * Run commands by creating an anonymous pipe (cmd1 | cmd2).
 */
static bool run_on_pipe(command_t *cmd1, command_t *cmd2, int level,
		command_t *father)
{
	/* Redirects the output of cmd1 to the input of cmd2. */

	// create pipe
	int pipeFD[2];

	int ret = pipe(pipeFD);

	if (ret != 0)
		return SHELL_EXIT;

	int pid1, pid2;

	// first child process
	pid1 = fork();
	if (pid1 == 0) {
		// the first process will only write
		close(pipeFD[READ]);
		dup2(pipeFD[WRITE], STDOUT_FILENO);
		close(pipeFD[WRITE]);

		ret = parse_command(cmd1, level + 1, father);

		exit(ret);
	}


	// second child process
	pid2 = fork();
	if (pid2 == 0) {
		// the 2nd process will only read
		close(pipeFD[WRITE]);
		dup2(pipeFD[READ], STDIN_FILENO);
		close(pipeFD[READ]);

		ret = parse_command(cmd2, level + 1, father);

		exit(ret);
	}

	// parent process
	// clean up pipe fd
	close(pipeFD[0]);
	close(pipeFD[1]);

	int status1, status2;

	// wait for children to end
	waitpid(pid1, &status1, 0);
	waitpid(pid2, &status2, 0);

	if (WIFEXITED(status2))
		return WEXITSTATUS(status2);

	return SHELL_EXIT;
}

/**
 * Parse and execute a command.
 */
int parse_command(command_t *c, int level, command_t *father)
{
	/* sanity checks */
	if (c == NULL || level < 0)
		return SHELL_EXIT;

	// return value
	int ret = -1;
	// we don't have any operation to apply between commands
	// meaning we were only given 1 command
	if (c->op == OP_NONE) {
		/* Execute a simple command. */
		ret = parse_simple(c->scmd, level, father);
		return ret;
	}

	switch (c->op) {
	case OP_SEQUENTIAL:
		/* Execute the commands one after the other. */
		ret = parse_command(c->cmd1, level + 1, c);

		if (ret == SHELL_EXIT)
			return ret;

		ret = parse_command(c->cmd2, level + 1, c);
		break;

	case OP_PARALLEL:
		/* Executes the commands simultaneously. */
		ret = run_in_parallel(c->cmd1, c->cmd2, level + 1, c);
		break;

	case OP_CONDITIONAL_NZERO:
		/* Execute the second command only if the first one
		 * returns non zero.
		 */
		ret = parse_command(c->cmd1, level + 1, c);

		if (ret == SHELL_EXIT)
			return ret;

		if (ret != 0)
			ret = parse_command(c->cmd2, level + 1, c);
		break;

	case OP_CONDITIONAL_ZERO:
		/* Execute the second command only if the first one
		 * returns zero.
		 */
		ret = parse_command(c->cmd1, level + 1, c);

		if (ret == SHELL_EXIT)
			return ret;

		if (ret == 0)
			ret = parse_command(c->cmd2, level + 1, c);
		break;

	case OP_PIPE:
		/* Redirects the output of the first command to the
		 * input of the second.
		 */
		ret = run_on_pipe(c->cmd1, c->cmd2, level + 1, c);
		break;

	default:
		return SHELL_EXIT;
	}

	return ret;
}
