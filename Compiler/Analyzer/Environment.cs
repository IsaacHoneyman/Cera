namespace Cera.Compiler.Analyzer;

public class Environment(Environment? parent = null)
{
    private readonly Dictionary<string, Symbol> locals = [];

    private readonly Environment? parent = parent;
    public Environment? Parent => parent;

    public void Define(string name, Symbol symbol)
    {
        locals[name] = symbol;
    }

    public Symbol? Resolve(string name)
    {
        if (locals.TryGetValue(name, out var symbol)) return symbol;
        if (parent != null) return parent.Resolve(name);
        return null;
    }

    public (Symbol? Symbol, string Name) ResolveValue(string mangledName, string name)
    {
        if (locals.TryGetValue(mangledName, out var hidden)) return (hidden, mangledName);
        if (locals.TryGetValue(name, out var symbol) && symbol is not GenericParamSymbol) return (symbol, name);
        return parent != null ? parent.ResolveValue(mangledName, name) : (null, name);
    }

    public TypeSymbol? ResolveType(string name)
    {
        if (locals.TryGetValue(name, out var symbol) && symbol is TypeSymbol type) return type;
        return parent?.ResolveType(name);
    }

    public IEnumerable<Symbol> GetLocalSymbols() { return locals.Values; }

    public void MergeFrom(Environment other)
    {
        foreach (var kvp in other.locals)
        {
            if (!locals.ContainsKey(kvp.Key)) locals[kvp.Key] = kvp.Value;
        }
    }

    public static Environment None() { return new Environment(); }
    
}