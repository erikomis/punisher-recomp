Set WshShell = CreateObject("WScript.Shell")
Set fso = CreateObject("Scripting.FileSystemObject")
root = fso.GetParentFolderName(WScript.ScriptFullName)
WshShell.CurrentDirectory = root
WshShell.Run "pythonw ""installer\punisher_installer.py""", 0, False
