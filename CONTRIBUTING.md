# Sharing fixes and features

Thank you for helping improve this project! If you’ve fixed a bug
or added something useful in your own fork, you’re very welcome
to share it through a pull request. AI-assisted changes are
welcome too. Seeing exactly what you changed and what worked
for you can be a big help.

I treat pull requests as suggestions and examples of possible
solutions. Please keep in mind that I’m unlikely to formally
review or merge them, even when they contain a valid fix or a
great idea. I may use them as a reference while developing my
own implementation.

If your contribution helps shape a change I make, I’ll credit
you and link to your PR in the resulting commit or release
notes. Your help deserves recognition whether or not your
code is merged.

Please include a little context about the problem, what you
changed, and any testing you’ve done.

I appreciate you taking the time to share your work—thank you!

## Building the Windows UI

Use a Visual Studio Developer PowerShell with the v143 C++ desktop tools and a Windows SDK that includes C++/WinRT. From the repository root, run the following commands.

```powershell
msbuild AppSandbox.sln /t:Restore /p:RestorePackagesConfig=true
msbuild AppSandbox.vcxproj /m /p:Platform=x64 /p:Configuration=Debug
```

This builds the core, manager and viewer. The manager and viewer each host WinUI 3 controls on their UI thread. The basic-session viewer retains its RDP ActiveX surface and the IDD viewer retains its Direct3D renderer. Headless and GPU broker modes skip WinUI initialization.
