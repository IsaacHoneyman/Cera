using Cera.Compiler.Logging;
using Cera.Compiler.Parser;
using Cera.Compiler.Backend;

namespace Cera.Compiler;

public class Compiler
{
    private readonly string filePath;
    private readonly Diagnostics diag;

    private Compiler(string filePath, Diagnostics diag)
    {
        this.filePath = filePath;
        this.diag = diag;

        Compile();
    }

    private void Compile()
    {
        diag.Open();

        CompilerContext context = new(diag);
        FileAST? entryAST = null;
        try
        {
            entryAST = context.ResolveAndParse(filePath);
        }
        catch (CeraException)
        {
            diag.Close();
            Environment.Exit(1);
        }

        diag.EndSection(Diagnostics.TimerScope.Task,
            "Lexing & Parsing completed", $"Total files processed: {context.ParsedFiles.Count}");

        // --- NEW: Dump ASTs dynamically across the DAG ---
        foreach (var fileAST in context.ParsedFiles.Values)
        {
            diag.TryASTDump(fileAST);
        }

        Analyzer.Analyzer a = new(context.ParsedFiles, diag);
        Dictionary<string, Analyzer.Environment> e = [];
        Dictionary<INodeAST, string> r = [];

        try { (e, r) = a.Analyze(); }
        catch (AnalyzerException)
        {
            diag.Close();
            Environment.Exit(1);
        }

        // --- FIX: Uncomment and pass the localEnvs dictionary ---
        diag.TryAnalyzerDump(e);
        
        diag.EndSection(Diagnostics.TimerScope.Task, "Analysis completed");

        Emitter em = new(context.ParsedFiles, e, r, diag);
        Module? m = null;

        try { m = em.Compile(); }
        catch (EmitterException)
        {
            diag.Close();
            Environment.Exit(1);
        }

        BinaryExporter.Export(m, $"Out/ByteCode/{Path.GetFileNameWithoutExtension(filePath)}.cerabc");

        diag.TryEmitterDump(m);
        diag.EndSection(Diagnostics.TimerScope.Task, "Emission completed");

        diag.EndSection(Diagnostics.TimerScope.Global, "Compilation completed");
        diag.Close();
    }

    private static bool[] GenerateDiagnosticsArgs(string[] args)
    {
        bool[] diagArgs = new bool[6];
        diagArgs[1] = args.Contains("--verbose") || args.Contains("-v");

        bool dumpAll = args.Contains("--dump") || args.Contains("-d");
        diagArgs[2] = dumpAll || args.Contains("--tokens") || args.Contains("-t");
        diagArgs[3] = dumpAll || args.Contains("--ast") || args.Contains("-a");
        diagArgs[4] = dumpAll || args.Contains("--analyzer") || args.Contains("-s");
        diagArgs[5] = dumpAll || args.Contains("--emitter") || args.Contains("-e");

        diagArgs[0] = diagArgs[2] || diagArgs[3] || diagArgs[4] || diagArgs[5];

        return diagArgs;
    }

    public static void Main(string[] args)
    {
        Diagnostics diag = new(GenerateDiagnosticsArgs(args));

        string? filePath = args.FirstOrDefault(a => !a.StartsWith('-'));

        if (string.IsNullOrWhiteSpace(filePath))
        {
            diag.LogError("No file path specified. Usage: compiler 'filepath' [flags]");
            Environment.Exit(1);
        }

        Directory.CreateDirectory("Out/Dump");
        Directory.CreateDirectory("Out/ByteCode");

        _ = new Compiler(filePath, diag);
    }
}