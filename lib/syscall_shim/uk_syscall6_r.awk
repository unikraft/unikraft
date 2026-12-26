BEGIN {
	print "/* Auto generated file. DO NOT EDIT */\n\n"

	print "#include <uk/print.h>"
	print "#include <uk/syscall.h>"
	print "#include <uk/bits/syscall_linuxabi.h>\n"

	print "\nlong __used uk_syscall6_r_e(struct ukarch_execenv *execenv)"
	print "{"
	print "\tlong ret;"
	print "\n\tswitch (_UK_EXECENV_REGS_GET(execenv, __syscall_rsyscall)) {"
}

/[a-zA-Z0-9]+-[0-9]+/{
	name = $1
	sys_name = "SYS_" name
	uk_syscall_r = "uk_syscall_r_" name
	uk_syscall_r_e = "uk_syscall_r_e_" name
	args_nr = $2 + 0
	# These two calls need the return context of the original caller.
	if ($2 !~ /e$/ || (name != "clone" && name != "vfork")) {
		c_names[++c_count] = name
		c_args[c_count] = args_nr
	}
	printf "\n#ifdef HAVE_uk_syscall_%s\n", name;
	printf "\tcase %s:\n", sys_name;
	printf "\n#ifdef HAVE_uk_syscall_e_%s\n", name;
	printf "\t\tret = %s((long)execenv);\n", uk_syscall_r_e;
	printf "#else /* !HAVE_uk_syscall_e_%s */\n", name;
	printf "\t\tret = %s(\n\t\t\t\t\t", uk_syscall_r;
	for (i = 0; i < args_nr - 1; i++)
		printf("_UK_EXECENV_REGS_GET(execenv, __syscall_rarg%d), ", i)
	if (args_nr > 0)
		printf("_UK_EXECENV_REGS_GET(execenv, __syscall_rarg%d)", args_nr - 1)
	printf(");\n")
	printf "\n#endif /* !HAVE_uk_syscall_e_%s */\n\n", name;
	printf "\t\tbreak;\n"
	printf "\n#endif /* HAVE_uk_syscall_%s */\n", name;
}

END {
	printf "\tdefault:\n"
	printf "\t\tuk_pr_debug(\"syscall \\\"%%s\\\" is not available\\n\", uk_syscall_name(_UK_EXECENV_REGS_GET(execenv, __syscall_rsyscall)));\n"
	printf "\t\tret = -ENOSYS;\n"
	printf "\t}\n"
	printf "\treturn ret;\n"
	printf "}\n"

	print "\nlong uk_syscall6_r(long nr, long arg1 __maybe_unused,"
	print "\t\t   long arg2 __maybe_unused, long arg3 __maybe_unused,"
	print "\t\t   long arg4 __maybe_unused, long arg5 __maybe_unused,"
	print "\t\t   long arg6 __maybe_unused)"
	print "{"
	print "\tswitch (nr) {"
	for (i = 1; i <= c_count; i++) {
		name = c_names[i]
		args_nr = c_args[i]
		printf "#ifdef HAVE_uk_syscall_%s\n", name
		printf "\tcase SYS_%s:\n", name
		printf "\t\treturn uk_syscall_r_%s(", name
		for (arg = 1; arg < args_nr; arg++)
			printf "arg%d, ", arg
		if (args_nr > 0)
			printf "arg%d", args_nr
		print ");"
		printf "#endif /* HAVE_uk_syscall_%s */\n", name
	}
	print "\tdefault:"
	print "\t\tuk_pr_debug(\"syscall \\\"%s\\\" is not available\\n\","
	print "\t\t\t    uk_syscall_name(nr));"
	print "\t\treturn -ENOSYS;"
	print "\t}"
	print "}"
}
