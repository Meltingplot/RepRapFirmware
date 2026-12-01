// Differential test of the expression evaluator (Tools/expression-diff, see README.md there): the main of build/expression-diff.
// ../expression-fuzz/expression_fuzz.cpp includes this file instead of the fuzz driver when FUZZ_EXPRESSION_DIFF is defined, so the
// program has the same real RRF code, the same played object model, variables and G-code buffer, and the same stack model as the fuzz
// target (../expression-fuzz/README.md, "What is real and what is played").
//
//   build/expression-diff [-parse] [<file>]
//
// Reads expressions from <file> (or standard input), one per line. Empty lines and lines that start with "//" are skipped. For each
// expression it prints one line:
//   <type> <text>     the value of Parse(true) followed by CheckForExtraCharacters, as the EvaluateExpression request of the SBC
//                     interface runs them (SbcInterface.cpp:817-819). <text> is ExpressionValue::AppendAsString without quotes, as
//                     echo (StringParser.cpp:968) and a {...} string parameter (StringParser.cpp:1675) convert a value to text.
//                     <type> is null, bool, char, int, uint, uint64, float(<digits>) with the digit count of the value
//                     (ExpressionValue::param, which GetFloatFormatString uses and DataTransfer.cpp:1740-1745 sends to DSF),
//                     string (CString or HeapString), array (HeapArray or ObjectModelArray), object, or type<n> for the other
//                     TypeCodes (TypeCode.h)
//   error <message>   the GCodeException, as GetMessage writes it without a G-code buffer, which is what the SBC interface sends back
//                     (SbcInterface.cpp:848-853). The parser gets column -1, like ExpressionParser(gb, text) of the SBC interface
//                     (ExpressionParser.cpp:93-96), so there is no column in the message
// With -parse: Parse(false) followed by CheckForExtraCharacters, the way RRF parses an operand that it does not evaluate, and the line is
// "parsed" or "error <message>".
//
// Every expression starts from the same state: the global variables and job.file.customInfo of Initialise(), the local variables,
// parameters, iterations (2), line (42), result (1, last result warning) and input (1) of SetUpBuffer(). The board stack budget is
// FUZZ_STACK_BYTES (default 4096), as in the fuzz target.

#include <string>

namespace
{
	const char *_ecv_array TypeName(TypeCode t) noexcept
	{
		switch (t)
		{
		case TypeCode::None:				return "null";
		case TypeCode::Bool_tc:				return "bool";
		case TypeCode::Char:				return "char";
		case TypeCode::Int32:				return "int";
		case TypeCode::Uint32:				return "uint";
		case TypeCode::Uint64:				return "uint64";
		case TypeCode::Float:				return "float";
		case TypeCode::CString:
		case TypeCode::HeapString:			return "string";
		case TypeCode::HeapArray:
		case TypeCode::ObjectModelArray:	return "array";
		case TypeCode::ObjectModel_tc:		return "object";
		default:							return nullptr;
		}
	}

	// Evaluate or parse one expression and print its line
	void DiffLine(const std::string& line, bool parseOnly) noexcept
	{
		SetUpBuffer();
		const size_t len = line.size();
		char *const text = static_cast<char *>(malloc(len + 1));			// exactly as long as the expression, as in the fuzz target
		memcpy(text, line.data(), len);

		String<2048> out;
		FuzzStack::Begin(stackBytes);
		const size_t depthBefore = FuzzStack::Depth();
		try
		{
			ExpressionParser parser(&fuzzGb, text, text + len, -1);
			if (parseOnly)
			{
				(void)parser.Parse(false);
				parser.CheckForExtraCharacters();
				out.copy("parsed");
			}
			else
			{
				const ExpressionValue val = parser.Parse(true);
				parser.CheckForExtraCharacters();
				const char *_ecv_array const name = TypeName(val.GetType());
				if (name == nullptr)
				{
					out.printf("type%u", (unsigned int)val.GetType());
				}
				else if (val.GetType() == TypeCode::Float)
				{
					out.printf("float(%u)", (unsigned int)val.param);
				}
				else
				{
					out.copy(name);
				}
				out.cat(' ');
				val.AppendAsString(out.GetRef(), false);
			}
		}
		catch (const GCodeException& e)
		{
			FuzzStack::SetDepth(depthBefore);				// clang does not call the exit hooks while it unwinds (g++ does)
			String<StringLength256> message;
			e.GetMessage(message.GetRef(), nullptr);
			out.printf("error %s", message.c_str());
		}
		FuzzStack::Begin(0);
		if (theFile.open) { FuzzReport("file-leak", "fileread() left its file open"); }
		if (Heap::heapLock.readers != 0 || Heap::heapLock.writers != 0) { FuzzReport("heap-lock-leak", "heapLock still held after the evaluation"); }
		free(text);
		fuzzGb.variables.Clear();
		printf("%s\n", out.c_str());
	}
}

int main(int argc, char **argv)
{
	bool parseOnly = false;
	const char *fileName = nullptr;
	for (int i = 1; i < argc; ++i)
	{
		if (strcmp(argv[i], "-parse") == 0)
		{
			parseOnly = true;
		}
		else if (fileName == nullptr && argv[i][0] != '-')
		{
			fileName = argv[i];
		}
		else
		{
			fprintf(stderr, "usage: %s [-parse] [<file>]\n", argv[0]);
			return 2;
		}
	}

	FILE *const f = (fileName == nullptr) ? stdin : fopen(fileName, "rb");
	if (f == nullptr)
	{
		fprintf(stderr, "cannot open %s\n", fileName);
		return 2;
	}

	Initialise();
	std::string line;
	for (int ch; (ch = fgetc(f)) != EOF || !line.empty(); )
	{
		if (ch != EOF && ch != '\n')
		{
			line.push_back((char)ch);
			continue;
		}
		if (!line.empty() && line.back() == '\r')
		{
			line.pop_back();
		}
		if (!line.empty() && line.compare(0, 2, "//") != 0)
		{
			DiffLine(line, parseOnly);
		}
		line.clear();
		if (ch == EOF)
		{
			break;
		}
	}
	if (f != stdin)
	{
		fclose(f);
	}
	return 0;
}
