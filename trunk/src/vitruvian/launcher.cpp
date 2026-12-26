// /system/apps/Guitarix: the application the Deskbar lists, with Guitarix's signature and icon. It runs the guitarix-vitruvian
// script (which gives Guitarix a HaiWay window server) with what it was given, then quits.
#include <Application.h>

#include <stdio.h>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

static const char* kScript = "/usr/bin/guitarix-vitruvian";


class Launcher : public BApplication {
public:
	Launcher() : BApplication("application/x-vnd.Guitarix") {}

	virtual void ArgvReceived(int32 argc, char** argv)
	{
		for (int32 i = 1; i < argc; i++)
			fArgs.push_back(argv[i]);
	}

	virtual void ReadyToRun()
	{
		std::vector<char*> args;
		args.push_back(const_cast<char*>(kScript));
		for (size_t i = 0; i < fArgs.size(); i++)
			args.push_back(const_cast<char*>(fArgs[i].c_str()));
		args.push_back(NULL);

		// twice, so that Guitarix is nobody's child and no zombie stays behind
		pid_t child = fork();
		if (child == 0) {
			if (fork() != 0)
				_exit(0);
			setsid();
			execv(kScript, args.data());
			fprintf(stderr, "Guitarix: cannot run %s\n", kScript);
			_exit(127);
		}
		if (child > 0)
			waitpid(child, NULL, 0);
		PostMessage(B_QUIT_REQUESTED);
	}

private:
	std::vector<std::string> fArgs;
};


int
main()
{
	Launcher app;
	app.Run();
	return 0;
}
