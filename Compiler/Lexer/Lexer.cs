namespace Cera.Compiler.Lexer;

using System.Diagnostics.CodeAnalysis;
using System.Runtime.CompilerServices;
using System.Text.RegularExpressions;
using Cera.Compiler.Logging;

public class Lexer(string content, string file, Diagnostics diag)
{
    private readonly string content = content;
    private readonly string file = file;
    private readonly List<Token> tokens = [];

    private int index = 0;
    private int line = 1;
    private int column = 1;
    private int tokenStartLine = 1;
    private int tokenStartColumn = 1;

    private bool consumed = false;

    public List<Token> Lex()
    {
        diag.DetailLog($"Lexing {content.Length} characters from '{file}'");

        while (!(index >= content.Length))
        {
            ScanToken();
        }

        //tokens.Add(new Token(TokenType.EOF, "", line, column, file));
        diag.EndSection(Diagnostics.TimerScope.SubTask, $"'{file}' completed lexing", $"{tokens.Count} tokens found");
        
        return tokens;
    }

    private void ScanToken()
    {
        char c = Peek();
        consumed = false;

        tokenStartLine = line;
        tokenStartColumn = column;

        switch (c)
        {
            // white space, consume
            case ' ': case '\r': case '\t': case '\n': break;

            // arithmetic
            case '+': Emit(TokenType.Plus, "+"); break;
            case '-':
                if (Match('>')) Emit(TokenType.Arrow, "->");
                else Emit(TokenType.Minus, "-");
                break;
            case '*': Emit(TokenType.Star, "*"); break;
            case '/':
                if (Match('/'))
                {
                    ConsumeSingleLineComment();
                    consumed = true;
                }
                else if (Match('*')) ConsumeBlockComment();
                else Emit(TokenType.Slash, "/");
                break;
            case '%': Emit(TokenType.Mod, "%"); break;

            // relational & assignment
            case '=':
                if (Match('=')) Emit(TokenType.EqualEqual, "==");
                else Emit(TokenType.Equal, "=");
                break;
            case '!':
                if (Match('=')) Emit(TokenType.NotEqual, "!=");
                else Emit(TokenType.Not, "!");
                break;
            case '<':
                if (Match('=')) Emit(TokenType.LesserEqual, "<=");
                else if (Match('<')) Emit(TokenType.LShift, "<<");
                else Emit(TokenType.Lesser, "<");
                break;
            case '>':
                if (Match('=')) Emit(TokenType.GreaterEqual, ">=");
                else if (Match('>')) Emit(TokenType.RShift, ">>");
                else Emit(TokenType.Greater, ">");
                break;

            // bitwise & logical
            case '&':
                if (Match('&')) Emit(TokenType.And, "&&");
                else Emit(TokenType.BitAnd, "&");
                break;
            case '|':
                if (Match('|')) Emit(TokenType.Or, "||");
                else Emit(TokenType.Pipe, "|");
                break;
            case '^': Emit(TokenType.BitXor, "^"); break;
            case '~': Emit(TokenType.BitNot, "~"); break;

            // Structural
            case ':':
                if (Match(':')) Emit(TokenType.ColonColon, "::");
                else Emit(TokenType.Colon, ":");
                break;
            case '?': Emit(TokenType.Question, "?"); break;
            case '_': Emit(TokenType.WildCard, "_"); break;

            // Puncation
            case '(': Emit(TokenType.LPar, "("); break;
            case ')': Emit(TokenType.RPar, ")"); break;
            case '{': Emit(TokenType.LBrace, "{"); break;
            case '}': Emit(TokenType.RBrace, "}"); break;
            case '[': Emit(TokenType.LBracket, "["); break;
            case ']': Emit(TokenType.RBracket, "]"); break;
            case ';': Emit(TokenType.Semicolon, ";"); break;
            case ',': Emit(TokenType.Comma, ","); break;

            case '\'': ConsumeCharLiteral(); break;
            case '"': ConsumeStringLiteral(); break;

            default:
                if (char.IsAsciiDigit(c)) ConsumeNumberLiteral();
                else if (char.IsAsciiLetter(c)) ConsumeWordLiteral();
                else FatalError($"Invalid char '{c}' found");
                break;
        }

        if (!consumed) Advance();
    }

    // --- Consumers ---

    private void ConsumeNumberLiteral()
    {
        consumed = true;

        int start = index;
        bool isFloat = false;

        while (char.IsAsciiDigit(Peek()) || (Peek() == '.' && char.IsAsciiDigit(PeekNext())))
        {
            if (Peek() == '.')
            {
                if (isFloat) break;
                isFloat = true;
            }
            Advance();
        }

        Emit(isFloat ? TokenType.FloatLiteral : TokenType.IntLiteral, content[start..index]);
    }

    private void ConsumeWordLiteral()
    {
        consumed = true;

        int start = index;
        bool isConstructor = char.IsUpper(content[start]);

        while (char.IsAsciiLetterOrDigit(Peek()) || Peek() == '_') Advance();

        string lexeme = content[start..index];

        if (Token.KeywordTokens.TryGetValue(lexeme, out TokenType type)) Emit(type, lexeme);
        else Emit(isConstructor ? TokenType.Constructor : TokenType.Identifier, lexeme);
    }

    private void ConsumeSingleLineComment()
    {
        consumed = true;

        while (Peek() != '\n' && Peek() != '\0') Advance();
    }

    private void ConsumeBlockComment()
    {
        consumed = true;

        Advance(); // opening '*'
        int depth = 1;

        while (Peek() != '\0')
        {
            if (Peek() == '*' && PeekNext() == '/')
            {
                Advance(); Advance();
                if (--depth == 0) return;
            }
            else if (Peek() == '/' && PeekNext() == '*')
            {
                Advance(); Advance();
                depth++;
            }
            else Advance();
        }

        FatalError("Unterminated block comment");
    }

    private void ConsumeCharLiteral()
    {
        consumed = true;

        int start = index;
        Advance();

        // '\' is a plain backslash
        bool isEscape = Peek() == '\\' && !(PeekNext() == '\'' && PeekNext(2) != '\'');
        if (isEscape) { Advance(); Advance(); }

        while (Peek() != '\'' && Peek() != '\0' && Peek() != '\n') Advance();
        if (Peek() == '\'') Advance();
        else FatalError("Unterminated char literal");

        string value = content[(start + 1)..(index - 1)];
        if (isEscape) value = Unescape(value);

        if (value.Length == 0 || value.Length != (char.IsSurrogatePair(value, 0) ? 2 : 1) || char.IsLowSurrogate(value[^1]) != char.IsHighSurrogate(value[0]))
            FatalError("Char literal must contain exactly one character");

        Emit(TokenType.CharLiteral, $"'{value}'");
    }

    private void ConsumeStringLiteral()
    {
        consumed = true;

        int start = index;
        Advance();

        while (Peek() != '"' && Peek() != '\0' && Peek() != '\n')
        {
            if (Peek() == '\\' && PeekNext() != '\n') Advance(); // skip escaped char
            Advance();
        }

        if (Peek() == '"') Advance();
        else
        {
            FatalError("Unterminated string literal");
        }

        Emit(TokenType.StringLiteral, Unescape(content[start..index]));
    }

    // --- Helper Methods ---

    private string Unescape(string text)
    {
        try { return Regex.Unescape(text); }
        catch (ArgumentException) { FatalError("Invalid escape sequence"); return ""; }
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private void Advance()
    {
        if (index >= content.Length) return;

        if (content[index] == '\n')
        {
            column = 0;
            line++;
        }

        index++;
        column++;
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private void Emit(TokenType tag, string lexeme)
    {
        tokens.Add(new Token(tag, lexeme, tokenStartLine, tokenStartColumn, file));
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private bool Match(char expected)
    {
        if (PeekNext() == expected)
        {
            Advance();
            return true;
        }
        return false;
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private char Peek()
    {
        if (index >= content.Length) return '\0';
        return content[index];
    }

    [MethodImpl(MethodImplOptions.AggressiveInlining)]
    private char PeekNext(int distance = 1)
    {
        if (index + distance >= content.Length) return '\0';
        return content[index + distance];
    }

    [DoesNotReturn]
    private void FatalError(string message)
    {
        LexerException e = new(message, tokenStartLine, tokenStartColumn, file);
        diag.LogError(e.Message);
        throw e;
    }
}