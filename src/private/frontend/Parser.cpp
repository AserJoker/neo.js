// frontend/Parser.cpp - 语法分析器框架实现
//
// 分派函数只路由，具体节点由 parseXxx 构造；每个 parseXxx 负责自己的
// 子节点、token 消费与 SourceRange。

#include "frontend/Parser.h"

#include <utility>

namespace neo::frontend {

namespace {

// 属性名可以是任意 IdentifierName，包括保留字（obj.default）。
// TokenKind 中 Break..False 是连续的固定保留字区间。
bool isIdentifierName(TokenKind kind) {
    if (kind == TokenKind::Identifier) return true;
    const int value = static_cast<int>(kind);
    return value >= static_cast<int>(TokenKind::Break) &&
           value <= static_cast<int>(TokenKind::False);
}

// 判断 token 是否能作为表达式的起始（用于 yield 的可选参数）。
bool canStartExpression(TokenKind kind) {
    switch (kind) {
        case TokenKind::EndOfInput:
        case TokenKind::Semicolon:
        case TokenKind::RightBrace:
        case TokenKind::RightParen:
        case TokenKind::RightBracket:
        case TokenKind::Comma:
        case TokenKind::Colon:
        case TokenKind::Arrow:
            return false;
        default:
            return true;
    }
}

// 从模板 token 的源码切片提取 raw 值：去掉首尾定界符（` / } / ${），
// 保留转义序列原文，行终止符 CRLF / CR 归一化为 LF。
std::string templateRawFromLexeme(std::string_view lexeme) {
    size_t begin = 0;
    if (!lexeme.empty() && (lexeme.front() == '`' || lexeme.front() == '}')) {
        begin = 1;
    }
    size_t end = lexeme.size();
    if (end >= begin + 2 && lexeme.substr(end - 2) == "${") {
        end -= 2;
    } else if (end > begin && lexeme.back() == '`') {
        end -= 1;
    }
    std::string raw;
    raw.reserve(end - begin);
    for (size_t i = begin; i < end; ++i) {
        if (lexeme[i] == '\r') {
            raw.push_back('\n');
            if (i + 1 < end && lexeme[i + 1] == '\n') ++i;
        } else {
            raw.push_back(lexeme[i]);
        }
    }
    return raw;
}

bool isPropertyNameStart(TokenKind kind) {
    return isIdentifierName(kind) || kind == TokenKind::StringLiteral ||
           kind == TokenKind::NumericLiteral ||
           kind == TokenKind::BigIntLiteral ||
           kind == TokenKind::LeftBracket;
}

struct BinaryOperatorInfo {
    BinaryOperator op;
    int precedence;
    bool rightAssociative;
};

bool binaryOperator(TokenKind kind, BinaryOperatorInfo& info) {
    switch (kind) {
        case TokenKind::BitOr:
            info = {BinaryOperator::BitOr, 3, false};
            return true;
        case TokenKind::BitXor:
            info = {BinaryOperator::BitXor, 4, false};
            return true;
        case TokenKind::BitAnd:
            info = {BinaryOperator::BitAnd, 5, false};
            return true;
        case TokenKind::EqualEqual:
            info = {BinaryOperator::Equal, 6, false};
            return true;
        case TokenKind::NotEqual:
            info = {BinaryOperator::NotEqual, 6, false};
            return true;
        case TokenKind::StrictEqual:
            info = {BinaryOperator::StrictEqual, 6, false};
            return true;
        case TokenKind::StrictNotEqual:
            info = {BinaryOperator::StrictNotEqual, 6, false};
            return true;
        case TokenKind::LessThan:
            info = {BinaryOperator::LessThan, 7, false};
            return true;
        case TokenKind::GreaterThan:
            info = {BinaryOperator::GreaterThan, 7, false};
            return true;
        case TokenKind::LessThanEqual:
            info = {BinaryOperator::LessThanEqual, 7, false};
            return true;
        case TokenKind::GreaterThanEqual:
            info = {BinaryOperator::GreaterThanEqual, 7, false};
            return true;
        case TokenKind::In:
            info = {BinaryOperator::In, 7, false};
            return true;
        case TokenKind::InstanceOf:
            info = {BinaryOperator::InstanceOf, 7, false};
            return true;
        case TokenKind::LeftShift:
            info = {BinaryOperator::LeftShift, 8, false};
            return true;
        case TokenKind::RightShift:
            info = {BinaryOperator::RightShift, 8, false};
            return true;
        case TokenKind::UnsignedRightShift:
            info = {BinaryOperator::UnsignedRightShift, 8, false};
            return true;
        case TokenKind::Plus:
            info = {BinaryOperator::Add, 9, false};
            return true;
        case TokenKind::Minus:
            info = {BinaryOperator::Subtract, 9, false};
            return true;
        case TokenKind::Star:
            info = {BinaryOperator::Multiply, 10, false};
            return true;
        case TokenKind::Slash:
            info = {BinaryOperator::Divide, 10, false};
            return true;
        case TokenKind::Percent:
            info = {BinaryOperator::Remainder, 10, false};
            return true;
        case TokenKind::StarStar:
            info = {BinaryOperator::Exponentiate, 11, true};
            return true;
        default:
            return false;
    }
}

struct LogicalOperatorInfo {
    LogicalOperator op;
    int precedence;
};

bool logicalOperator(TokenKind kind, LogicalOperatorInfo& info) {
    switch (kind) {
        case TokenKind::LogicalOr:
            info = {LogicalOperator::Or, 1};
            return true;
        case TokenKind::NullishCoalescing:
            info = {LogicalOperator::Nullish, 1};
            return true;
        case TokenKind::LogicalAnd:
            info = {LogicalOperator::And, 2};
            return true;
        default:
            return false;
    }
}

bool assignmentOperator(TokenKind kind, AssignmentOperator& op) {
    switch (kind) {
        case TokenKind::Assign:
            op = AssignmentOperator::Assign;
            return true;
        case TokenKind::PlusAssign:
            op = AssignmentOperator::Add;
            return true;
        case TokenKind::MinusAssign:
            op = AssignmentOperator::Subtract;
            return true;
        case TokenKind::StarAssign:
            op = AssignmentOperator::Multiply;
            return true;
        case TokenKind::SlashAssign:
            op = AssignmentOperator::Divide;
            return true;
        case TokenKind::PercentAssign:
            op = AssignmentOperator::Remainder;
            return true;
        case TokenKind::StarStarAssign:
            op = AssignmentOperator::Exponentiate;
            return true;
        case TokenKind::LeftShiftAssign:
            op = AssignmentOperator::LeftShift;
            return true;
        case TokenKind::RightShiftAssign:
            op = AssignmentOperator::RightShift;
            return true;
        case TokenKind::UnsignedRightShiftAssign:
            op = AssignmentOperator::UnsignedRightShift;
            return true;
        case TokenKind::BitAndAssign:
            op = AssignmentOperator::BitAnd;
            return true;
        case TokenKind::BitOrAssign:
            op = AssignmentOperator::BitOr;
            return true;
        case TokenKind::BitXorAssign:
            op = AssignmentOperator::BitXor;
            return true;
        case TokenKind::LogicalAndAssign:
            op = AssignmentOperator::LogicalAnd;
            return true;
        case TokenKind::LogicalOrAssign:
            op = AssignmentOperator::LogicalOr;
            return true;
        case TokenKind::NullishAssign:
            op = AssignmentOperator::Nullish;
            return true;
        default:
            return false;
    }
}

bool isSimpleAssignmentTarget(const Node* node) {
    // Annex B（web-compat）：sloppy 下调用表达式可作为赋值目标，运行时抛
    // ReferenceError；严格模式的早期错误由 StrictnessPass 负责。
    return node != nullptr && (node->kind() == NodeKind::Identifier ||
                               node->kind() == NodeKind::MemberExpression ||
                               node->kind() == NodeKind::CallExpression);
}

bool isForInOfLeft(const Node* node) {
    if (node == nullptr) return false;
    return node->kind() == NodeKind::VariableDeclaration ||
           node->kind() == NodeKind::Identifier ||
           node->kind() == NodeKind::MemberExpression ||
           node->kind() == NodeKind::CallExpression ||
           node->kind() == NodeKind::ArrayPattern ||
           node->kind() == NodeKind::ObjectPattern;
}

bool isUnparenthesizedLogical(const Node* node, LogicalOperator op) {
    if (node == nullptr || node->kind() != NodeKind::LogicalExpression) {
        return false;
    }
    if (node->isParenthesized()) return false;
    return static_cast<const LogicalExpression*>(node)->op == op;
}

bool updateOperator(TokenKind kind, UpdateOperator& op) {
    switch (kind) {
        case TokenKind::PlusPlus:
            op = UpdateOperator::Increment;
            return true;
        case TokenKind::MinusMinus:
            op = UpdateOperator::Decrement;
            return true;
        default:
            return false;
    }
}

bool unaryOperator(TokenKind kind, UnaryOperator& op) {
    switch (kind) {
        case TokenKind::Delete:
            op = UnaryOperator::Delete;
            return true;
        case TokenKind::Void:
            op = UnaryOperator::Void;
            return true;
        case TokenKind::TypeOf:
            op = UnaryOperator::TypeOf;
            return true;
        case TokenKind::Plus:
            op = UnaryOperator::Plus;
            return true;
        case TokenKind::Minus:
            op = UnaryOperator::Minus;
            return true;
        case TokenKind::BitNot:
            op = UnaryOperator::BitNot;
            return true;
        case TokenKind::LogicalNot:
            op = UnaryOperator::LogicalNot;
            return true;
        default:
            return false;
    }
}

}  // namespace

Parser::Parser(std::string_view source, ParserOptions options)
    // Annex B.1.3 HTML-like comments 适用于 Script 与 eval 代码（含动态
    // Function 的合成源码），仅 Module 禁止。
    : lexer_(source, options.sourceType != SourceType::Module),
      source_(source),
      options_(options) {
    // 程序起始位置是表达式起始位置，`/` 应优先按正则扫描。
    advance(LexicalGoal::RegExp);
}

ParseResult Parser::parseProgram() {
    // 每次 parse 从 1 重新分配节点 id；Sema/desugar 新建节点沿用同一空间。
    NodeIdScope idScope;
    const SourceLocation start = current_.start;
    NodeList body;
    bool inDirectivePrologue = true;
    const SourceType sourceType = options_.sourceType;
    // 模块顶层允许 await；嵌套函数/箭头会自行保存并恢复该状态。
    if (sourceType == SourceType::Module) inAsync_ = true;

    while (!at(TokenKind::EndOfInput)) {
        NodePtr statement;
        if (at(TokenKind::Export)) {
            // export 只允许出现在模块顶层；是否允许由 ModulePass 判定。
            inDirectivePrologue = false;
            statement = parseExportDeclaration();
        } else if (at(TokenKind::Import) && isImportDeclarationStart()) {
            // import 声明只允许出现在模块顶层；import(...) / import.meta
            // 是表达式，仍走普通语句。
            inDirectivePrologue = false;
            statement = parseImportDeclaration();
        } else {
            statement = parseStatementListItem(inDirectivePrologue);
        }
        if (statement == nullptr) {
            inDirectivePrologue = false;
            synchronize();
            continue;
        }
        body.push_back(std::move(statement));
    }

    ParseResult result;
    result.program = std::make_unique<Program>(
        SourceRange{start, previousEnd_}, std::move(body), sourceType,
        std::string(source_));
    result.errors = std::move(errors_);
    return result;
}

bool Parser::match(TokenKind kind) {
    if (!at(kind)) return false;
    advance();
    return true;
}

bool Parser::expect(TokenKind kind, std::string_view what) {
    if (match(kind)) return true;
    error(current_.start, "Expected " + std::string(what));
    return false;
}

bool Parser::consumeSemicolon() {
    if (match(TokenKind::Semicolon)) return true;
    if (at(TokenKind::RightBrace) || at(TokenKind::EndOfInput) ||
        current_.precededByLineTerminator) {
        return true;
    }
    error(current_.start, "Expected ';'");
    return false;
}

void Parser::advance(LexicalGoal goal) {
    previousEnd_ = current_.end;
    currentStart_ = lexer_.save();
    current_ = lexer_.next({goal});
    if (current_.kind == TokenKind::Illegal) {
        error(current_.start, current_.text);
    }
}

Token Parser::peek(LexicalGoal goal) {
    const LexerState state = lexer_.save();
    Token token = lexer_.next({goal});
    lexer_.restore(state);
    return token;
}

void Parser::rescan(LexicalGoal goal) {
    lexer_.restore(currentStart_);
    current_ = lexer_.next({goal});
    if (current_.kind == TokenKind::Illegal) {
        error(current_.start, current_.text);
    }
}

void Parser::error(SourceLocation location, std::string message) {
    errors_.push_back(ParseError{location, std::move(message)});
}

void Parser::synchronize(bool stopAtRightBrace) {
    while (!at(TokenKind::EndOfInput)) {
        if (stopAtRightBrace && at(TokenKind::RightBrace)) return;
        if (at(TokenKind::Semicolon) || at(TokenKind::RightBrace)) {
            advance();
            return;
        }
        advance();
    }
}

// ---------------------------------------------------------------------------
// 语句
// ---------------------------------------------------------------------------

NodePtr Parser::parseStatementListItem(bool& inDirectivePrologue) {
    NodePtr statement = parseStatement();
    if (statement == nullptr) return nullptr;

    if (!inDirectivePrologue) return statement;

    // 指令序言只接受“裸字符串字面量”表达式语句；任何延续（二元/成员/调用/
    // 括号）都会让顶层节点不再是 StringLiteral，从而结束指令序言。
    if (statement->kind() != NodeKind::ExpressionStatement) {
        inDirectivePrologue = false;
        return statement;
    }
    auto* expressionStatement =
        static_cast<ExpressionStatement*>(statement.get());
    if (expressionStatement->expression == nullptr ||
        expressionStatement->expression->kind() != NodeKind::StringLiteral ||
        expressionStatement->expression->isParenthesized()) {
        inDirectivePrologue = false;
        return statement;
    }

    // 严格性不在 Parser 判定；Directive 节点保留给 Sema。
    return parseDirective(std::move(statement));
}

NodePtr Parser::parseDirective(NodePtr statement) {
    auto* expressionStatement =
        static_cast<ExpressionStatement*>(statement.get());
    NodePtr expression = std::move(expressionStatement->expression);
    auto* literal = static_cast<StringLiteral*>(expression.get());

    std::string value = literal->value;
    const SourceRange literalRange = literal->range();
    const std::string_view source = lexer_.stream().source();
    const size_t length = literalRange.end.offset - literalRange.start.offset;
    std::string raw(source.substr(literalRange.start.offset, length));

    return std::make_unique<Directive>(
        statement->range(), std::move(value), std::move(raw),
        literal->legacyOctalEscape, literal->legacyEightOrNine);
}

NodePtr Parser::parseStatement(bool allowDeclaration) {
    if (at(TokenKind::LeftBrace)) return parseBlockStatement();
    if (at(TokenKind::Semicolon)) return parseEmptyStatement();
    if (at(TokenKind::Var) || at(TokenKind::Const)) {
        if (!allowDeclaration && at(TokenKind::Const)) {
            error(current_.start,
                  "Lexical declaration cannot appear in a single-statement context");
            return nullptr;
        }
        return parseVariableDeclaration();
    }
    if (at(TokenKind::Identifier) && current_.text == "let" &&
        !current_.hasEscape && isLetDeclarationStart()) {
        if (!allowDeclaration) {
            // 单语句位置不允许词法声明：`let [` 受 ExpressionStatement 的
            // lookahead 限制直接报错；其余按表达式语句解析，换行处由 ASI
            // 拆成 `let` 与后续语句。
            if (peek().kind == TokenKind::LeftBracket) {
                error(current_.start,
                      "Lexical declaration cannot appear in a single-statement context");
                return nullptr;
            }
            return parseExpressionStatement();
        }
        return parseVariableDeclaration();
    }
    if (at(TokenKind::If)) return parseIfStatement();
    if (at(TokenKind::While)) return parseWhileStatement();
    if (at(TokenKind::Do)) return parseDoWhileStatement();
    if (at(TokenKind::For)) return parseForStatement();
    if (at(TokenKind::Return)) return parseReturnStatement();
    if (at(TokenKind::Throw)) return parseThrowStatement();
    if (at(TokenKind::Break)) return parseBreakStatement();
    if (at(TokenKind::Continue)) return parseContinueStatement();
    if (at(TokenKind::Try)) return parseTryStatement();
    if (at(TokenKind::Switch)) return parseSwitchStatement();
    if (at(TokenKind::With)) return parseWithStatement();
    if (at(TokenKind::Debugger)) return parseDebuggerStatement();
    if (at(TokenKind::Function)) {
        // Annex B 只允许普通 function 声明出现在单语句位置；
        // generator 声明不在允许之列。
        if (!allowDeclaration && peek().kind == TokenKind::Star) {
            error(current_.start,
                  "Generator declaration cannot appear in a single-statement context");
            return nullptr;
        }
        return parseFunctionDeclaration(false);
    }
    if (isAsyncFunctionStart()) {
        if (!allowDeclaration) {
            error(current_.start,
                  "Async function declaration cannot appear in a single-statement context");
            return nullptr;
        }
        return parseFunctionDeclaration(true);
    }
    if (at(TokenKind::Class)) {
        if (!allowDeclaration) {
            error(current_.start,
                  "Class declaration cannot appear in a single-statement context");
            return nullptr;
        }
        return parseClassDeclaration();
    }
    if (at(TokenKind::Identifier) && peek().kind == TokenKind::Colon) {
        return parseLabeledStatement();
    }
    return parseExpressionStatement();
}

NodePtr Parser::parseLabeledStatement() {
    const SourceLocation start = current_.start;
    std::string label = current_.text;
    // await/yield 在对应上下文中不能作 LabelIdentifier；含转义的保留字也不行。
    if ((inAsync_ && label == "await") ||
        (inGenerator_ && label == "yield") ||
        // class static block 内 `await` 不能作 LabelIdentifier（不跨函数/
        // 静态块边界，inStaticBlock_ 在进入函数时已重置）。
        (inStaticBlock_ && label == "await") ||
        (current_.hasEscape && isReservedWord(label))) {
        error(current_.start,
              "'" + label + "' is not a valid label identifier here");
        return nullptr;
    }
    advance();  // label
    if (!expect(TokenKind::Colon, "':'")) return nullptr;

    NodePtr body = parseStatement(false);
    if (body == nullptr) return nullptr;

    return std::make_unique<LabeledStatement>(
        rangeFrom(start), std::move(label), std::move(body));
}

NodePtr Parser::parseWithStatement() {
    const SourceLocation start = current_.start;
    advance();  // 'with'

    if (!expect(TokenKind::LeftParen, "'('")) return nullptr;
    NodePtr object = parseExpression();
    if (object == nullptr) return nullptr;
    if (!expect(TokenKind::RightParen, "')'")) return nullptr;

    NodePtr body = parseStatement(false);
    if (body == nullptr) return nullptr;

    return std::make_unique<WithStatement>(rangeFrom(start), std::move(object),
                                           std::move(body));
}

NodePtr Parser::parseDebuggerStatement() {
    const SourceLocation start = current_.start;
    advance();  // 'debugger'
    if (!consumeSemicolon()) return nullptr;
    return std::make_unique<DebuggerStatement>(rangeFrom(start));
}

bool Parser::isAsyncFunctionStart() {
    // async 是上下文关键字：只有紧跟同一行的 function 才构成异步函数。
    if (!at(TokenKind::Identifier) || current_.text != "async" ||
        current_.hasEscape) {
        return false;
    }
    const Token next = peek();
    return next.kind == TokenKind::Function &&
           !next.precededByLineTerminator;
}

NodePtr Parser::parseFunctionDeclaration(bool async) {
    const SourceLocation start = current_.start;
    if (async) advance();  // 'async'
    if (!expect(TokenKind::Function, "'function'")) return nullptr;

    const bool generator = match(TokenKind::Star);

    // 名字是否必需由 Sema 在遍历语法树时判定（普通声明必需，
    // export default 可匿名），Parser 只记录实际出现的名字。
    NodePtr id;
    if (at(TokenKind::Identifier)) {
        id = parseIdentifier();
    }
    // 函数名规则（§15.2 各产生式）：生成器名恒禁 yield（+Yield），
    // async generator 名恒禁 await（+Await）；普通/async 函数名继承外层
    // 上下文的 await（含 class 静态块的 +Await），但不继承 yield。
    if (id && id->kind() == NodeKind::Identifier) {
        const auto& name = static_cast<const Identifier&>(*id).name;
        // BindingIdentifier[?Yield] 只继承外层生成器上下文；顶层非严格
        // `function* yield(){}` 合法（严格模式由 StrictnessPass 拒绝）。
        const bool forbidYield = inGenerator_;
        const bool forbidAwait =
            (async && generator) || (!generator && (inAsync_ || inStaticBlock_));
        if ((forbidYield && name == "yield") ||
            (forbidAwait && name == "await")) {
            error(id->range().start,
                  "'" + name + "' is not a valid function name here");
        }
    }

    // 形参同样处于 [+Yield]/[+Await] 上下文：await/yield 不能作绑定标识符。
    // 普通/生成器/async 函数的形参与函数体都是 ~Await，静态块的 +Await 不穿透。
    const bool savedAsync = inAsync_;
    const bool savedGenerator = inGenerator_;
    const bool savedStaticBlock = inStaticBlock_;
    inAsync_ = async;
    inGenerator_ = generator;
    inStaticBlock_ = false;
    NodeList params;
    if (!parseFormalParameters(params)) {
        inAsync_ = savedAsync;
        inGenerator_ = savedGenerator;
        inStaticBlock_ = savedStaticBlock;
        return nullptr;
    }
    NodePtr body = parseFunctionBody();
    inAsync_ = savedAsync;
    inGenerator_ = savedGenerator;
    inStaticBlock_ = savedStaticBlock;
    if (body == nullptr) return nullptr;
    rescan(LexicalGoal::RegExp);

    return std::make_unique<FunctionDeclaration>(
        rangeFrom(start), std::move(id), std::move(params), std::move(body),
        async, generator);
}

NodePtr Parser::parseFunctionExpression(bool async) {
    const SourceLocation start = current_.start;
    if (async) advance();  // 'async'
    if (!expect(TokenKind::Function, "'function'")) return nullptr;

    const bool generator = match(TokenKind::Star);

    // 函数表达式的名字可选（命名函数表达式）。
    NodePtr id;
    if (at(TokenKind::Identifier)) {
        id = parseIdentifier();
    }
    // 函数名规则（§15.2 各产生式）：FunctionExpression 是函数边界，名字与
    // 形参/体都用 [~Yield, ~Await]，不继承外层上下文（生成器体内的
    // `(function yield(){})` 合法）；GeneratorExpression 的名字恒为 +Yield。
    if (id && id->kind() == NodeKind::Identifier) {
        const auto& name = static_cast<const Identifier&>(*id).name;
        const bool forbidYield = generator;
        const bool forbidAwait = async;
        if ((forbidYield && name == "yield") ||
            (forbidAwait && name == "await")) {
            error(id->range().start,
                  "'" + name + "' is not a valid function name here");
        }
    }

    // 形参同样处于 [+Yield]/[+Await] 上下文：await/yield 不能作绑定标识符。
    // 普通/生成器/async 函数的形参与函数体都是 ~Await，静态块的 +Await 不穿透。
    const bool savedAsync = inAsync_;
    const bool savedGenerator = inGenerator_;
    const bool savedStaticBlock = inStaticBlock_;
    inAsync_ = async;
    inGenerator_ = generator;
    inStaticBlock_ = false;
    NodeList params;
    if (!parseFormalParameters(params)) {
        inAsync_ = savedAsync;
        inGenerator_ = savedGenerator;
        inStaticBlock_ = savedStaticBlock;
        return nullptr;
    }
    NodePtr body = parseFunctionBody();
    inAsync_ = savedAsync;
    inGenerator_ = savedGenerator;
    inStaticBlock_ = savedStaticBlock;
    if (body == nullptr) return nullptr;
    rescan(LexicalGoal::Div);

    return std::make_unique<FunctionExpression>(
        rangeFrom(start), std::move(id), std::move(params), std::move(body),
        async, generator);
}

bool Parser::parseFormalParameters(NodeList& params) {
    struct DepthGuard {
        int& depth;
        explicit DepthGuard(int& d) : depth(d) { ++depth; }
        ~DepthGuard() { --depth; }
    } guard(formalParameterDepth_);
    if (!expect(TokenKind::LeftParen, "'('")) return false;
    if (match(TokenKind::RightParen)) return true;

    while (true) {
        if (at(TokenKind::Ellipsis)) {
            NodePtr rest = parseRestElement();
            if (rest == nullptr) return false;
            params.push_back(std::move(rest));
            // rest 参数必须是最后一个，且后面不能有逗号。
            if (at(TokenKind::Comma)) {
                error(current_.start, "Rest parameter must be last");
                return false;
            }
            break;
        }

        NodePtr param = parseBindingElement();
        if (param == nullptr) return false;
        params.push_back(std::move(param));

        if (!match(TokenKind::Comma)) break;
        if (at(TokenKind::RightParen)) break;  // 尾随逗号
    }

    return expect(TokenKind::RightParen, "')'");
}

NodePtr Parser::parseRestElement() {
    const SourceLocation start = current_.start;
    if (!expect(TokenKind::Ellipsis, "'...'")) return nullptr;
    NodePtr argument = parseBindingPattern();
    if (argument == nullptr) return nullptr;
    return std::make_unique<RestElement>(rangeFrom(start),
                                         std::move(argument));
}

NodePtr Parser::parseSpreadElement() {
    const SourceLocation start = current_.start;
    if (!expect(TokenKind::Ellipsis, "'...'")) return nullptr;
    NodePtr argument = parseAssignmentExpression();
    if (argument == nullptr) return nullptr;
    return std::make_unique<SpreadElement>(rangeFrom(start),
                                           std::move(argument));
}

NodePtr Parser::parseFunctionBody() {
    const SourceLocation start = current_.start;
    if (!expect(TokenKind::LeftBrace, "'{'")) return nullptr;
    // 函数体是新函数上下文，形参深度不再约束其内部表达式。
    const int savedFormalDepth = formalParameterDepth_;
    formalParameterDepth_ = 0;

    // 函数体有自己的指令序言；严格性由 Sema 根据 Directive 节点判定。
    bool inDirectivePrologue = true;
    NodeList body;
    while (!at(TokenKind::RightBrace) && !at(TokenKind::EndOfInput)) {
        NodePtr statement = parseStatementListItem(inDirectivePrologue);
        if (statement != nullptr) {
            body.push_back(std::move(statement));
        } else {
            synchronize(true);
        }
    }

    const bool closed = expect(TokenKind::RightBrace, "'}'");
    formalParameterDepth_ = savedFormalDepth;
    if (!closed) return nullptr;
    return std::make_unique<BlockStatement>(rangeFrom(start), std::move(body));
}

// ---------------------------------------------------------------------------
// class
// ---------------------------------------------------------------------------

NodePtr Parser::parseClassDeclaration() {
    const SourceLocation start = current_.start;
    advance();  // 'class'

    // 名字是否必需由 Sema 判定（export default 可匿名）。
    NodePtr id;
    if (at(TokenKind::Identifier)) {
        id = parseIdentifier();
    }
    // class 名是 BindingIdentifier[?Yield, ?Await]。
    if (id && id->kind() == NodeKind::Identifier) {
        const auto& name = static_cast<const Identifier&>(*id).name;
        if ((inAsync_ && name == "await") ||
            (inGenerator_ && name == "yield") ||
            (inStaticBlock_ && name == "await")) {
            error(id->range().start,
                  "'" + name + "' is not a valid class name here");
        }
    }

    NodePtr superClass;
    if (match(TokenKind::Extends)) {
        superClass = parseLeftHandSideExpression();
        if (superClass == nullptr) return nullptr;
    }

    NodePtr body = parseClassBody();
    if (body == nullptr) return nullptr;
    rescan(LexicalGoal::RegExp);

    return std::make_unique<ClassDeclaration>(
        rangeFrom(start), std::move(id), std::move(superClass),
        std::move(body));
}

NodePtr Parser::parseClassExpression() {
    const SourceLocation start = current_.start;
    advance();  // 'class'

    NodePtr id;
    if (at(TokenKind::Identifier)) {
        id = parseIdentifier();
    }
    // class 名是 BindingIdentifier[?Yield, ?Await]。
    if (id && id->kind() == NodeKind::Identifier) {
        const auto& name = static_cast<const Identifier&>(*id).name;
        if ((inAsync_ && name == "await") ||
            (inGenerator_ && name == "yield") ||
            (inStaticBlock_ && name == "await")) {
            error(id->range().start,
                  "'" + name + "' is not a valid class name here");
        }
    }

    NodePtr superClass;
    if (match(TokenKind::Extends)) {
        superClass = parseLeftHandSideExpression();
        if (superClass == nullptr) return nullptr;
    }

    NodePtr body = parseClassBody();
    if (body == nullptr) return nullptr;
    rescan(LexicalGoal::Div);

    return std::make_unique<ClassExpression>(
        rangeFrom(start), std::move(id), std::move(superClass),
        std::move(body));
}

NodePtr Parser::parseClassBody() {
    const SourceLocation start = current_.start;

    // class 体恒为严格模式代码，由 Sema 根据节点类型判定。
    if (!expect(TokenKind::LeftBrace, "'{'")) return nullptr;

    NodeList elements;
    while (!at(TokenKind::RightBrace) && !at(TokenKind::EndOfInput)) {
        if (match(TokenKind::Semicolon)) continue;
        NodePtr element = parseClassElement();
        if (element == nullptr) return nullptr;
        elements.push_back(std::move(element));
    }

    if (!expect(TokenKind::RightBrace, "'}'")) return nullptr;
    return std::make_unique<ClassBody>(rangeFrom(start), std::move(elements));
}

NodePtr Parser::parseStaticBlock() {
    const SourceLocation start = current_.start;

    // 静态块不在 async/generator 上下文中。
    const bool savedAsync = inAsync_;
    const bool savedGenerator = inGenerator_;
    const bool savedStaticBlock = inStaticBlock_;
    inAsync_ = false;
    inGenerator_ = false;
    inStaticBlock_ = true;

    NodePtr block = parseBlockStatement();
    inAsync_ = savedAsync;
    inGenerator_ = savedGenerator;
    inStaticBlock_ = savedStaticBlock;
    if (block == nullptr) return nullptr;

    auto* blockStatement = static_cast<BlockStatement*>(block.get());
    return std::make_unique<StaticBlock>(rangeFrom(start),
                                         std::move(blockStatement->body));
}

NodePtr Parser::parseClassKey(bool& computed, bool& identifierKey) {
    if (at(TokenKind::PrivateIdentifier)) {
        const SourceLocation start = current_.start;
        std::string name = current_.text;
        advance();
        computed = false;
        identifierKey = false;
        return std::make_unique<PrivateIdentifier>(rangeFrom(start),
                                                   std::move(name));
    }
    return parsePropertyKey(computed, identifierKey);
}

NodePtr Parser::parseClassElement() {
    SourceLocation start = current_.start;

    bool isStatic = false;
    if (at(TokenKind::Identifier) && current_.text == "static" &&
        !current_.hasEscape) {
        const Token next = peek();
        if (next.kind == TokenKind::LeftBrace) {
            advance();  // 'static'
            return parseStaticBlock();
        }
        if (next.kind == TokenKind::Star ||
            next.kind == TokenKind::PrivateIdentifier ||
            isPropertyNameStart(next.kind)) {
            isStatic = true;
            advance();  // 'static'
            // 方法源码切片不含 `static` 前缀（§20.2.3.3 取方法定义本身）；
            // 后续 get/set/async/* 属于定义的一部分，起点落在其 token 上。
            start = current_.start;
        }
    }

    // 生成器方法：*key() {}
    if (at(TokenKind::Star)) {
        advance();
        return parseClassMethod(start, isStatic, false, true,
                                MethodKind::Method);
    }

    // get/set 访问器（上下文关键字须逐字出现，含转义则不是关键字）
    if (at(TokenKind::Identifier) && !current_.hasEscape &&
        (current_.text == "get" || current_.text == "set")) {
        const Token next = peek();
        if (next.kind == TokenKind::PrivateIdentifier ||
            isPropertyNameStart(next.kind)) {
            const bool getter = current_.text == "get";
            advance();  // 'get' / 'set'
            return parseClassMethod(start, isStatic, false, false,
                                    getter ? MethodKind::Get
                                           : MethodKind::Set);
        }
    }

    // async 方法：async key() {} / async *key() {}
    if (at(TokenKind::Identifier) && current_.text == "async" &&
        !current_.hasEscape) {
        const Token next = peek();
        if (!next.precededByLineTerminator &&
            (next.kind == TokenKind::Star ||
             next.kind == TokenKind::PrivateIdentifier ||
             isPropertyNameStart(next.kind))) {
            advance();  // 'async'
            const bool generator = match(TokenKind::Star);
            return parseClassMethod(start, isStatic, true, generator,
                                    MethodKind::Method);
        }
    }

    bool computed = false;
    bool identifierKey = false;
    NodePtr key = parseClassKey(computed, identifierKey);
    if (key == nullptr) return nullptr;

    if (at(TokenKind::LeftParen)) {
        MethodKind methodKind = MethodKind::Method;
        if (!isStatic && !computed) {
            if ((key->kind() == NodeKind::Identifier &&
                 static_cast<const Identifier&>(*key).name == "constructor") ||
                (key->kind() == NodeKind::StringLiteral &&
                 static_cast<const StringLiteral&>(*key).value ==
                     "constructor")) {
                methodKind = MethodKind::Constructor;
            }
        }
        return parseClassMethodWithKey(start, std::move(key), computed,
                                       isStatic, false, false, methodKind);
    }

    // 字段：key; / key = value;
    NodePtr value;
    if (match(TokenKind::Assign)) {
        // 字段初始化器不在 async/generator 上下文中。
        const bool savedAsync = inAsync_;
        const bool savedGenerator = inGenerator_;
        inAsync_ = false;
        inGenerator_ = false;
        value = parseAssignmentExpression();
        inAsync_ = savedAsync;
        inGenerator_ = savedGenerator;
        if (value == nullptr) return nullptr;
    }
    if (!consumeSemicolon()) return nullptr;

    return std::make_unique<PropertyDefinition>(
        rangeFrom(start), std::move(key), std::move(value), computed, isStatic);
}

NodePtr Parser::parseClassMethod(SourceLocation start, bool isStatic,
                                 bool async, bool generator,
                                 MethodKind methodKind) {
    bool computed = false;
    bool identifierKey = false;
    NodePtr key = parseClassKey(computed, identifierKey);
    if (key == nullptr) return nullptr;
    return parseClassMethodWithKey(start, std::move(key), computed, isStatic,
                                   async, generator, methodKind);
}

NodePtr Parser::parseClassMethodWithKey(SourceLocation start, NodePtr key,
                                        bool computed, bool isStatic,
                                        bool async, bool generator,
                                        MethodKind methodKind) {
    // 形参同样处于 [+Yield]/[+Await] 上下文：await/yield 不能作绑定标识符。
    const bool savedAsync = inAsync_;
    const bool savedGenerator = inGenerator_;
    // 方法形参/函数体是 ~Await 上下文：class 静态块的 +Await 不穿透。
    const bool savedStaticBlock = inStaticBlock_;
    inAsync_ = async;
    inGenerator_ = generator;
    inStaticBlock_ = false;
    NodeList params;
    if (!parseFormalParameters(params)) {
        inAsync_ = savedAsync;
        inGenerator_ = savedGenerator;
        inStaticBlock_ = savedStaticBlock;
        return nullptr;
    }
    // 访问器形参约束：get 无参；set 恰好一个非 rest 形参（允许默认值）。
    if ((methodKind == MethodKind::Get && !params.empty()) ||
        (methodKind == MethodKind::Set &&
         (params.size() != 1 ||
          params.front()->kind() == NodeKind::RestElement))) {
        error(start, methodKind == MethodKind::Get
                         ? "Getter must not have parameters"
                         : "Setter must have exactly one parameter");
        inAsync_ = savedAsync;
        inGenerator_ = savedGenerator;
        inStaticBlock_ = savedStaticBlock;
        return nullptr;
    }
    NodePtr body = parseFunctionBody();
    inAsync_ = savedAsync;
    inGenerator_ = savedGenerator;
    inStaticBlock_ = savedStaticBlock;
    if (body == nullptr) return nullptr;
    rescan(LexicalGoal::Div);

    auto function = std::make_unique<FunctionExpression>(
        rangeFrom(start), nullptr, std::move(params), std::move(body), async,
        generator);
    function->isMethod = true;
    return std::make_unique<MethodDefinition>(
        rangeFrom(start), std::move(key), std::move(function), computed,
        isStatic, methodKind);
}

NodePtr Parser::parseSuperExpression() {
    const SourceLocation start = current_.start;
    advance();  // 'super'
    return std::make_unique<SuperExpression>(rangeFrom(start));
}

// ---------------------------------------------------------------------------
// 模块
// ---------------------------------------------------------------------------

bool Parser::isImportDeclarationStart() {
    const Token next = peek();
    return next.kind != TokenKind::LeftParen &&
           next.kind != TokenKind::Dot;
}

NodePtr Parser::parseImportDeclaration() {
    const SourceLocation start = current_.start;
    advance();  // 'import'

    NodeList specifiers;
    NodeList attributes;
    NodePtr source;

    if (at(TokenKind::StringLiteral)) {
        // 副作用导入：import "mod";
        source = parseStringLiteral();
        if (!parseImportAttributes(attributes)) return nullptr;
        if (!consumeSemicolon()) return nullptr;
        return std::make_unique<ImportDeclaration>(
            rangeFrom(start), std::move(specifiers), std::move(source),
            std::move(attributes));
    }

    if (at(TokenKind::Identifier)) {
        specifiers.push_back(parseImportDefaultSpecifier());
        if (specifiers.back() == nullptr) return nullptr;

        if (match(TokenKind::Comma)) {
            if (at(TokenKind::Star)) {
                specifiers.push_back(parseImportNamespaceSpecifier());
            } else if (at(TokenKind::LeftBrace)) {
                if (!parseImportSpecifiers(specifiers)) return nullptr;
            } else {
                error(current_.start, "Expected import specifier");
                return nullptr;
            }
            if (specifiers.back() == nullptr) return nullptr;
        }
    } else if (at(TokenKind::Star)) {
        specifiers.push_back(parseImportNamespaceSpecifier());
        if (specifiers.back() == nullptr) return nullptr;
    } else if (at(TokenKind::LeftBrace)) {
        if (!parseImportSpecifiers(specifiers)) return nullptr;
    } else {
        error(current_.start, "Expected import specifier or module source");
        return nullptr;
    }

    if (!at(TokenKind::Identifier) || current_.hasEscape ||
        current_.text != "from") {
        error(current_.start, "Expected 'from'");
        return nullptr;
    }
    advance();  // 'from'

    if (!at(TokenKind::StringLiteral)) {
        error(current_.start, "Expected module source");
        return nullptr;
    }
    source = parseStringLiteral();
    if (!parseImportAttributes(attributes)) return nullptr;
    if (!consumeSemicolon()) return nullptr;

    return std::make_unique<ImportDeclaration>(
        rangeFrom(start), std::move(specifiers), std::move(source),
        std::move(attributes));
}

bool Parser::parseImportAttributes(NodeList& attributes) {
    if (!at(TokenKind::With)) return true;
    advance();  // 'with'

    if (!expect(TokenKind::LeftBrace, "'{'")) return false;
    if (match(TokenKind::RightBrace)) return true;

    while (true) {
        NodePtr attribute = parseImportAttribute();
        if (attribute == nullptr) return false;
        attributes.push_back(std::move(attribute));

        if (!match(TokenKind::Comma)) break;
        if (at(TokenKind::RightBrace)) break;
    }

    return expect(TokenKind::RightBrace, "'}'");
}

NodePtr Parser::parseImportAttribute() {
    const SourceLocation start = current_.start;

    NodePtr key;
    if (at(TokenKind::StringLiteral)) {
        key = parseStringLiteral();
    } else {
        key = parseIdentifierName();
    }
    if (key == nullptr) return nullptr;

    if (!expect(TokenKind::Colon, "':'")) return nullptr;
    if (!at(TokenKind::StringLiteral)) {
        error(current_.start, "Expected string value in import attribute");
        return nullptr;
    }
    NodePtr value = parseStringLiteral();
    if (value == nullptr) return nullptr;

    return std::make_unique<ImportAttribute>(rangeFrom(start), std::move(key),
                                             std::move(value));
}

bool Parser::parseImportSpecifiers(NodeList& specifiers) {
    if (!expect(TokenKind::LeftBrace, "'{'")) return false;
    if (match(TokenKind::RightBrace)) return true;

    while (true) {
        NodePtr specifier = parseImportSpecifier();
        if (specifier == nullptr) return false;
        specifiers.push_back(std::move(specifier));

        if (!match(TokenKind::Comma)) break;
        if (at(TokenKind::RightBrace)) break;
    }

    return expect(TokenKind::RightBrace, "'}'");
}

NodePtr Parser::parseImportSpecifier() {
    const SourceLocation start = current_.start;
    const bool importedIsIdentifier = at(TokenKind::Identifier);

    NodePtr imported = parseModuleExportName();
    if (imported == nullptr) return nullptr;

    NodePtr local;
    if (at(TokenKind::Identifier) && !current_.hasEscape &&
        current_.text == "as") {
        advance();  // 'as'
        local = parseIdentifier();
        if (local == nullptr) return nullptr;
    } else {
        // 简写 import { a }：保留字必须写 as。
        if (!importedIsIdentifier) {
            error(current_.start, "Expected 'as'");
            return nullptr;
        }
        const auto* identifier = static_cast<const Identifier*>(imported.get());
        local = std::make_unique<Identifier>(identifier->range(),
                                             identifier->name);
    }

    return std::make_unique<ImportSpecifier>(rangeFrom(start),
                                             std::move(imported),
                                             std::move(local));
}

NodePtr Parser::parseImportDefaultSpecifier() {
    const SourceLocation start = current_.start;
    NodePtr local = parseIdentifier();
    if (local == nullptr) return nullptr;
    return std::make_unique<ImportDefaultSpecifier>(rangeFrom(start),
                                                    std::move(local));
}

NodePtr Parser::parseImportNamespaceSpecifier() {
    const SourceLocation start = current_.start;
    if (!expect(TokenKind::Star, "'*'")) return nullptr;
    if (!at(TokenKind::Identifier) || current_.hasEscape ||
        current_.text != "as") {
        error(current_.start, "Expected 'as'");
        return nullptr;
    }
    advance();  // 'as'
    NodePtr local = parseIdentifier();
    if (local == nullptr) return nullptr;
    return std::make_unique<ImportNamespaceSpecifier>(rangeFrom(start),
                                                      std::move(local));
}

NodePtr Parser::parseExportDeclaration() {
    const SourceLocation start = current_.start;
    advance();  // 'export'
    if (match(TokenKind::Default)) {
        return parseExportDefaultDeclaration(start);
    }
    if (at(TokenKind::Star)) {
        return parseExportAllDeclaration(start);
    }
    return parseExportNamedDeclaration(start);
}

NodePtr Parser::parseExportAllDeclaration(SourceLocation start) {
    advance();  // '*'

    NodePtr exported;
    if (at(TokenKind::Identifier) && !current_.hasEscape &&
        current_.text == "as") {
        advance();  // 'as'
        exported = parseModuleExportName();
        if (exported == nullptr) return nullptr;
    }

    if (!at(TokenKind::Identifier) || current_.hasEscape ||
        current_.text != "from") {
        error(current_.start, "Expected 'from'");
        return nullptr;
    }
    advance();  // 'from'

    if (!at(TokenKind::StringLiteral)) {
        error(current_.start, "Expected module source");
        return nullptr;
    }
    NodePtr source = parseStringLiteral();
    if (source == nullptr) return nullptr;
    NodeList attributes;
    if (!parseImportAttributes(attributes)) return nullptr;
    if (!consumeSemicolon()) return nullptr;

    return std::make_unique<ExportAllDeclaration>(
        rangeFrom(start), std::move(exported), std::move(source),
        std::move(attributes));
}

NodePtr Parser::parseExportNamedDeclaration(SourceLocation start) {
    NodePtr declaration;
    NodeList specifiers;
    NodeList attributes;
    NodePtr source;

    if (at(TokenKind::LeftBrace)) {
        if (!parseExportSpecifiers(specifiers)) return nullptr;
        if (at(TokenKind::Identifier) && !current_.hasEscape &&
            current_.text == "from") {
            advance();  // 'from'
            if (!at(TokenKind::StringLiteral)) {
                error(current_.start, "Expected module source");
                return nullptr;
            }
            source = parseStringLiteral();
            if (source == nullptr) return nullptr;
            if (!parseImportAttributes(attributes)) return nullptr;
        }
        if (!consumeSemicolon()) return nullptr;
        return std::make_unique<ExportNamedDeclaration>(
            rangeFrom(start), nullptr, std::move(specifiers),
            std::move(source), std::move(attributes));
    }

    if (at(TokenKind::Var) || at(TokenKind::Const) ||
        (at(TokenKind::Identifier) && current_.text == "let" &&
         !current_.hasEscape && isLetDeclarationStart())) {
        declaration = parseVariableDeclaration();
    } else if (at(TokenKind::Function)) {
        declaration = parseFunctionDeclaration(false);
    } else if (isAsyncFunctionStart()) {
        declaration = parseFunctionDeclaration(true);
    } else if (at(TokenKind::Class)) {
        declaration = parseClassDeclaration();
    } else {
        error(current_.start,
              "Expected declaration or export specifier list in export");
        return nullptr;
    }
    if (declaration == nullptr) return nullptr;

    return std::make_unique<ExportNamedDeclaration>(
        rangeFrom(start), std::move(declaration), std::move(specifiers),
        std::move(source), std::move(attributes));
}

bool Parser::parseExportSpecifiers(NodeList& specifiers) {
    if (!expect(TokenKind::LeftBrace, "'{'")) return false;
    if (match(TokenKind::RightBrace)) return true;

    while (true) {
        NodePtr specifier = parseExportSpecifier();
        if (specifier == nullptr) return false;
        specifiers.push_back(std::move(specifier));

        if (!match(TokenKind::Comma)) break;
        if (at(TokenKind::RightBrace)) break;
    }

    return expect(TokenKind::RightBrace, "'}'");
}

NodePtr Parser::parseExportSpecifier() {
    const SourceLocation start = current_.start;
    NodePtr local = parseModuleExportName();
    if (local == nullptr) return nullptr;

    NodePtr exported;
    if (at(TokenKind::Identifier) && !current_.hasEscape &&
        current_.text == "as") {
        advance();  // 'as'
        exported = parseModuleExportName();
        if (exported == nullptr) return nullptr;
    } else {
        // 简写 export { a }：exported 与 local 同名。
        // 字符串 local 仅在 export ... from 中合法，是否允许由 Sema 判定。
        if (local->kind() == NodeKind::Identifier) {
            const auto& identifier = static_cast<const Identifier&>(*local);
            exported = std::make_unique<Identifier>(identifier.range(),
                                                    identifier.name);
        } else if (local->kind() == NodeKind::StringLiteral) {
            const auto& literal = static_cast<const StringLiteral&>(*local);
            exported = std::make_unique<StringLiteral>(
                literal.range(), literal.value, literal.legacyOctalEscape,
                literal.legacyEightOrNine);
        } else {
            error(current_.start, "Expected 'as'");
            return nullptr;
        }
    }

    return std::make_unique<ExportSpecifier>(rangeFrom(start),
                                             std::move(local),
                                             std::move(exported));
}

NodePtr Parser::parseExportDefaultDeclaration(SourceLocation start) {
    NodePtr declaration;
    if (at(TokenKind::Function)) {
        declaration = parseFunctionDeclaration(false);
    } else if (isAsyncFunctionStart()) {
        declaration = parseFunctionDeclaration(true);
    } else if (at(TokenKind::Class)) {
        declaration = parseClassDeclaration();
    } else {
        // export default AssignmentExpression ;
        declaration = parseAssignmentExpression();
        if (declaration == nullptr) return nullptr;
        if (!consumeSemicolon()) return nullptr;
    }
    if (declaration == nullptr) return nullptr;

    return std::make_unique<ExportDefaultDeclaration>(rangeFrom(start),
                                                      std::move(declaration));
}

NodePtr Parser::parseSwitchStatement() {
    const SourceLocation start = current_.start;
    advance();  // 'switch'

    if (!expect(TokenKind::LeftParen, "'('")) return nullptr;
    NodePtr discriminant = parseExpression();
    if (discriminant == nullptr) return nullptr;
    if (!expect(TokenKind::RightParen, "')'")) return nullptr;
    if (!expect(TokenKind::LeftBrace, "'{'")) return nullptr;

    NodeList cases;
    bool sawDefault = false;
    while (!at(TokenKind::RightBrace) && !at(TokenKind::EndOfInput)) {
        NodePtr clause;
        if (at(TokenKind::Case)) {
            clause = parseSwitchCase(false);
        } else if (at(TokenKind::Default)) {
            if (sawDefault) {
                error(current_.start,
                      "More than one default clause in switch statement");
                return nullptr;
            }
            sawDefault = true;
            clause = parseSwitchCase(true);
        } else {
            error(current_.start, "Expected 'case' or 'default'");
            return nullptr;
        }
        if (clause == nullptr) return nullptr;
        cases.push_back(std::move(clause));
    }

    if (!expect(TokenKind::RightBrace, "'}'")) return nullptr;
    return std::make_unique<SwitchStatement>(
        rangeFrom(start), std::move(discriminant), std::move(cases));
}

NodePtr Parser::parseSwitchCase(bool isDefault) {
    const SourceLocation start = current_.start;
    advance();  // 'case' / 'default'

    NodePtr test;
    if (!isDefault) {
        test = parseExpression();
        if (test == nullptr) return nullptr;
    }
    if (!expect(TokenKind::Colon, "':'")) return nullptr;

    NodeList consequent;
    while (!at(TokenKind::Case) && !at(TokenKind::Default) &&
           !at(TokenKind::RightBrace) && !at(TokenKind::EndOfInput)) {
        NodePtr statement = parseStatement();
        if (statement == nullptr) break;
        consequent.push_back(std::move(statement));
    }

    return std::make_unique<SwitchCase>(rangeFrom(start), std::move(test),
                                        std::move(consequent));
}

NodePtr Parser::parseTryStatement() {
    const SourceLocation start = current_.start;
    advance();  // 'try'

    NodePtr block = parseBlockStatement();
    if (block == nullptr) return nullptr;

    NodePtr handler;
    if (at(TokenKind::Catch)) {
        handler = parseCatchClause();
        if (handler == nullptr) return nullptr;
    }

    NodePtr finalizer;
    if (at(TokenKind::Finally)) {
        advance();
        finalizer = parseBlockStatement();
        if (finalizer == nullptr) return nullptr;
    }

    if (handler == nullptr && finalizer == nullptr) {
        error(start, "Missing catch or finally after try");
        return nullptr;
    }

    return std::make_unique<TryStatement>(
        rangeFrom(start), std::move(block), std::move(handler),
        std::move(finalizer));
}

NodePtr Parser::parseCatchClause() {
    const SourceLocation start = current_.start;
    advance();  // 'catch'

    NodePtr param;
    if (at(TokenKind::LeftParen)) {
        advance();
        if (at(TokenKind::RightParen)) {
            error(current_.start, "Expected catch parameter");
            return nullptr;
        }
        param = parseBindingPattern();
        if (param == nullptr) return nullptr;
        if (!expect(TokenKind::RightParen, "')'")) return nullptr;
    }

    NodePtr body = parseBlockStatement();
    if (body == nullptr) return nullptr;

    return std::make_unique<CatchClause>(rangeFrom(start), std::move(param),
                                         std::move(body));
}

NodePtr Parser::parseBreakStatement() {
    const SourceLocation start = current_.start;
    advance();  // 'break'

    std::string label;
    if (at(TokenKind::Identifier) && !current_.precededByLineTerminator) {
        label = current_.text;
        advance();
    }

    if (!consumeSemicolon()) return nullptr;
    return std::make_unique<BreakStatement>(rangeFrom(start), std::move(label));
}

NodePtr Parser::parseContinueStatement() {
    const SourceLocation start = current_.start;
    advance();  // 'continue'

    std::string label;
    if (at(TokenKind::Identifier) && !current_.precededByLineTerminator) {
        label = current_.text;
        advance();
    }

    if (!consumeSemicolon()) return nullptr;
    return std::make_unique<ContinueStatement>(rangeFrom(start),
                                               std::move(label));
}

NodePtr Parser::parseThrowStatement() {
    const SourceLocation start = current_.start;
    advance();  // 'throw'

    // 受限产生式：throw 后不允许行终止符。
    if (current_.precededByLineTerminator) {
        error(current_.start, "Illegal newline after throw");
        return nullptr;
    }

    NodePtr argument = parseExpression();
    if (argument == nullptr) return nullptr;
    if (!consumeSemicolon()) return nullptr;

    return std::make_unique<ThrowStatement>(rangeFrom(start),
                                            std::move(argument));
}

NodePtr Parser::parseReturnStatement() {
    const SourceLocation start = current_.start;
    advance();  // 'return'

    // 受限产生式：return 后出现行终止符即视为无返回值。
    NodePtr argument;
    if (!at(TokenKind::Semicolon) && !at(TokenKind::RightBrace) &&
        !at(TokenKind::EndOfInput) && !current_.precededByLineTerminator) {
        argument = parseExpression();
        if (argument == nullptr) return nullptr;
    }

    if (!consumeSemicolon()) return nullptr;
    return std::make_unique<ReturnStatement>(rangeFrom(start),
                                             std::move(argument));
}

NodePtr Parser::parseForStatement() {
    const SourceLocation start = current_.start;
    advance();  // 'for'

    // for await (...) 只允许搭配 of；上下文合法性（是否在 async 函数 /
    // 模块顶层）留给 Sema。
    bool forAwait = false;
    if (at(TokenKind::Identifier) && current_.text == "await") {
        advance();  // 'await'
        forAwait = true;
    }

    if (!expect(TokenKind::LeftParen, "'('")) return nullptr;

    NodePtr init;
    if (!at(TokenKind::Semicolon)) {
        const bool declaration =
            at(TokenKind::Var) || at(TokenKind::Const) ||
            (at(TokenKind::Identifier) && current_.text == "let" &&
             !current_.hasEscape && isLetDeclarationStart());

        // for 头部用 [~In] 解析，避免把 for-in 的 in 当成二元运算符。
        const bool savedAllowIn = allowIn_;
        allowIn_ = false;
        init = declaration ? parseVariableDeclaration(false) : parseExpression();
        allowIn_ = savedAllowIn;
        if (init == nullptr) return nullptr;

        if (at(TokenKind::In)) {
            if (forAwait) {
                error(current_.start, "for await requires 'of'");
                return nullptr;
            }
            return parseForInStatement(std::move(init), start);
        }
        // `of` 是上下文关键字，含 Unicode 转义的标识符不能当关键字。
        if (at(TokenKind::Identifier) && current_.text == "of" &&
            !current_.hasEscape) {
            // for-of 的 lookahead ∉ { async of }：async 作为 LHS 后接 of 是
            // 语法错误；for-await-of 不受此限制（`for await (async of ...)` 合法）。
            if (!forAwait && init->kind() == NodeKind::Identifier) {
                auto& identifier = static_cast<Identifier&>(*init);
                const auto length = identifier.range().end.offset -
                                    identifier.range().start.offset;
                if (identifier.name == "async" && length == 5) {
                    error(identifier.range().start,
                          "'async' is not allowed as the left-hand side of for-of");
                    return nullptr;
                }
            }
            return parseForOfStatement(std::move(init), start, forAwait);
        }
        if (forAwait) {
            error(current_.start, "for await requires 'of'");
            return nullptr;
        }

        // 不是 for-in/of，const 声明必须有初始化。
        if (declaration) {
            const auto* variableDeclaration =
                static_cast<const VariableDeclaration*>(init.get());
            if (variableDeclaration->variableKind == VariableKind::Const) {
                for (const NodePtr& declarator :
                     variableDeclaration->declarations) {
                    if (static_cast<const VariableDeclarator*>(declarator.get())
                            ->init == nullptr) {
                        error(declarator->range().start,
                              "Missing initializer in const declaration");
                        return nullptr;
                    }
                }
            }
        }
    }
    if (forAwait) {
        error(current_.start, "for await requires 'of'");
        return nullptr;
    }
    if (!expect(TokenKind::Semicolon, "';'")) return nullptr;

    NodePtr test;
    if (!at(TokenKind::Semicolon)) {
        test = parseExpression();
        if (test == nullptr) return nullptr;
    }
    if (!expect(TokenKind::Semicolon, "';'")) return nullptr;

    NodePtr update;
    if (!at(TokenKind::RightParen)) {
        update = parseExpression();
        if (update == nullptr) return nullptr;
    }
    if (!expect(TokenKind::RightParen, "')'")) return nullptr;

    NodePtr body = parseStatement(false);
    if (body == nullptr) return nullptr;

    return std::make_unique<ForStatement>(
        rangeFrom(start), std::move(init), std::move(test), std::move(update),
        std::move(body));
}

NodePtr Parser::parseForInStatement(NodePtr left, SourceLocation start) {
    if (left->kind() == NodeKind::ArrayExpression ||
        left->kind() == NodeKind::ObjectExpression) {
        left = convertToAssignmentPattern(std::move(left));
        if (left == nullptr) return nullptr;
    }
    // Annex B 仅允许 sloppy 下 `for (var x = init in obj)` 的简单绑定；
    // let/const 以及解构模式一律不得带初始化器。
    if (left->kind() == NodeKind::VariableDeclaration) {
        auto& declaration = static_cast<VariableDeclaration&>(*left);
        // ForDeclaration ::= LetOrConst ForBinding（单个 declarator）。
        if (declaration.variableKind != VariableKind::Var &&
            declaration.declarations.size() != 1) {
            error(left->range().start,
                  "for-in loop variable declaration may not have more than one binding");
            return nullptr;
        }
        for (const NodePtr& declarator : declaration.declarations) {
            auto& entry = static_cast<VariableDeclarator&>(*declarator);
            if (entry.init == nullptr) continue;
            if (declaration.variableKind != VariableKind::Var ||
                entry.id->kind() != NodeKind::Identifier) {
                error(entry.init->range().start,
                      "for-in loop variable declaration may not have an initializer");
                return nullptr;
            }
        }
    }
    if (!isForInOfLeft(left.get())) {
        error(left->range().start, "Invalid left-hand side in for-in");
        return nullptr;
    }
    advance();  // 'in'

    NodePtr right = parseExpression();
    if (right == nullptr) return nullptr;
    if (!expect(TokenKind::RightParen, "')'")) return nullptr;

    NodePtr body = parseStatement(false);
    if (body == nullptr) return nullptr;

    return std::make_unique<ForInStatement>(
        rangeFrom(start), std::move(left), std::move(right), std::move(body));
}

NodePtr Parser::parseForOfStatement(NodePtr left, SourceLocation start,
                                    bool await) {
    if (left->kind() == NodeKind::ArrayExpression ||
        left->kind() == NodeKind::ObjectExpression) {
        left = convertToAssignmentPattern(std::move(left));
        if (left == nullptr) return nullptr;
    }
    // for-of 头部声明一律不得带初始化器（含 var）。
    if (left->kind() == NodeKind::VariableDeclaration) {
        auto& declaration = static_cast<VariableDeclaration&>(*left);
        // ForDeclaration ::= LetOrConst ForBinding（单个 declarator）。
        if (declaration.variableKind != VariableKind::Var &&
            declaration.declarations.size() != 1) {
            error(left->range().start,
                  "for-of loop variable declaration may not have more than one binding");
            return nullptr;
        }
        for (const NodePtr& declarator : declaration.declarations) {
            auto& entry = static_cast<VariableDeclarator&>(*declarator);
            if (entry.init != nullptr) {
                error(entry.init->range().start,
                      "for-of loop variable declaration may not have an initializer");
                return nullptr;
            }
        }
    }
    if (!isForInOfLeft(left.get())) {
        error(left->range().start, "Invalid left-hand side in for-of");
        return nullptr;
    }
    advance();  // 'of'

    // for-of 的右侧是 AssignmentExpression，逗号属于外层分隔。
    NodePtr right = parseAssignmentExpression();
    if (right == nullptr) return nullptr;
    if (!expect(TokenKind::RightParen, "')'")) return nullptr;

    NodePtr body = parseStatement(false);
    if (body == nullptr) return nullptr;

    return std::make_unique<ForOfStatement>(
        rangeFrom(start), std::move(left), std::move(right), std::move(body),
        await);
}

NodePtr Parser::parseDoWhileStatement() {
    const SourceLocation start = current_.start;
    advance();  // 'do'

    NodePtr body = parseStatement(false);
    if (body == nullptr) return nullptr;

    if (!expect(TokenKind::While, "'while'")) return nullptr;
    if (!expect(TokenKind::LeftParen, "'('")) return nullptr;
    NodePtr test = parseExpression();
    if (test == nullptr) return nullptr;
    if (!expect(TokenKind::RightParen, "')'")) return nullptr;

    // do-while 末尾的分号可由 ASI 无条件插入。
    match(TokenKind::Semicolon);

    return std::make_unique<DoWhileStatement>(rangeFrom(start),
                                              std::move(body), std::move(test));
}

NodePtr Parser::parseWhileStatement() {
    const SourceLocation start = current_.start;
    advance();  // 'while'

    if (!expect(TokenKind::LeftParen, "'('")) return nullptr;
    NodePtr test = parseExpression();
    if (test == nullptr) return nullptr;
    if (!expect(TokenKind::RightParen, "')'")) return nullptr;

    NodePtr body = parseStatement(false);
    if (body == nullptr) return nullptr;

    return std::make_unique<WhileStatement>(rangeFrom(start), std::move(test),
                                            std::move(body));
}

NodePtr Parser::parseIfStatement() {
    const SourceLocation start = current_.start;
    advance();  // 'if'

    if (!expect(TokenKind::LeftParen, "'('")) return nullptr;
    NodePtr test = parseExpression();
    if (test == nullptr) return nullptr;
    if (!expect(TokenKind::RightParen, "')'")) return nullptr;

    NodePtr consequent = parseStatement(false);
    if (consequent == nullptr) return nullptr;

    NodePtr alternate;
    if (match(TokenKind::Else)) {
        alternate = parseStatement(false);
        if (alternate == nullptr) return nullptr;
    }

    return std::make_unique<IfStatement>(
        rangeFrom(start), std::move(test), std::move(consequent),
        std::move(alternate));
}

bool Parser::isLetDeclarationStart() {
    // `let` 是上下文关键字：`let x` 是声明，`let = 1` / `let;` 是标识符。
    // 词法声明本身没有 [no LineTerminator here]，故换行不影响判定；
    // 单语句位置不允许声明时，才由 ASI 把 `let` 与后续语句拆开。
    const Token next = peek();
    return next.kind == TokenKind::Identifier ||
           next.kind == TokenKind::LeftBracket ||
           next.kind == TokenKind::LeftBrace;
}

NodePtr Parser::parseVariableDeclaration(bool consumeTerminator) {
    const SourceLocation start = current_.start;
    VariableKind kind = VariableKind::Var;
    if (at(TokenKind::Var)) {
        kind = VariableKind::Var;
    } else if (at(TokenKind::Const)) {
        kind = VariableKind::Const;
    } else {
        kind = VariableKind::Let;
    }
    advance();

    NodeList declarations;
    while (true) {
        NodePtr declarator = parseVariableDeclarator();
        if (declarator == nullptr) return nullptr;
        // for-in/of 头部允许 const 不带初始化，由 parseForStatement 区分。
        if (consumeTerminator && kind == VariableKind::Const &&
            static_cast<const VariableDeclarator*>(declarator.get())->init ==
                nullptr) {
            error(declarator->range().start,
                  "Missing initializer in const declaration");
            return nullptr;
        }
        declarations.push_back(std::move(declarator));
        if (!match(TokenKind::Comma)) break;
    }

    if (consumeTerminator && !consumeSemicolon()) return nullptr;
    return std::make_unique<VariableDeclaration>(
        rangeFrom(start), kind, std::move(declarations));
}

NodePtr Parser::parseVariableDeclarator() {
    const SourceLocation start = current_.start;
    NodePtr id = parseBindingPattern();
    if (id == nullptr) return nullptr;

    NodePtr init;
    if (match(TokenKind::Assign)) {
        init = parseAssignmentExpression();
        if (init == nullptr) return nullptr;
    }

    return std::make_unique<VariableDeclarator>(rangeFrom(start),
                                                std::move(id), std::move(init));
}

NodePtr Parser::parseBlockStatement() {
    const SourceLocation start = current_.start;
    if (!expect(TokenKind::LeftBrace, "'{'")) return nullptr;

    NodeList body;
    while (!at(TokenKind::RightBrace) && !at(TokenKind::EndOfInput)) {
        NodePtr statement = parseStatement();
        if (statement != nullptr) {
            body.push_back(std::move(statement));
        } else {
            synchronize(true);
        }
    }

    if (!expect(TokenKind::RightBrace, "'}'")) return nullptr;
    return std::make_unique<BlockStatement>(rangeFrom(start), std::move(body));
}

NodePtr Parser::parseEmptyStatement() {
    const SourceLocation start = current_.start;
    advance();
    return std::make_unique<EmptyStatement>(rangeFrom(start));
}

NodePtr Parser::parseExpressionStatement() {
    const SourceLocation start = current_.start;
    NodePtr expression = parseExpression();
    if (expression == nullptr) return nullptr;
    if (!consumeSemicolon()) return nullptr;
    return std::make_unique<ExpressionStatement>(rangeFrom(start),
                                                 std::move(expression));
}

// ---------------------------------------------------------------------------
// 表达式
// ---------------------------------------------------------------------------

NodePtr Parser::parseExpression() {
    return parseSequenceExpression();
}

NodePtr Parser::parseSequenceExpression() {
    NodePtr first = parseAssignmentExpression();
    if (first == nullptr) return nullptr;
    if (!at(TokenKind::Comma)) return first;

    const SourceLocation start = first->range().start;
    NodeList expressions;
    expressions.push_back(std::move(first));

    while (match(TokenKind::Comma)) {
        NodePtr next = parseAssignmentExpression();
        if (next == nullptr) return nullptr;
        expressions.push_back(std::move(next));
    }

    return std::make_unique<SequenceExpression>(rangeFrom(start),
                                                std::move(expressions));
}

bool Parser::isArrowFunctionStart() {
    if (at(TokenKind::LeftParen)) return parenthesizedArrowAhead();

    if (!at(TokenKind::Identifier)) return false;
    if (current_.text != "async" || current_.hasEscape) {
        // 单参数箭头函数：name => ...，=> 前不允许行终止符。
        const Token next = peek();
        return next.kind == TokenKind::Arrow &&
               !next.precededByLineTerminator;
    }

    // async 是上下文关键字：async [no LT] ArrowParameters [no LT] =>。
    const LexerState state = lexer_.save();
    const Token next = lexer_.next({LexicalGoal::Div});
    bool result = false;
    if (!next.precededByLineTerminator) {
        if (next.kind == TokenKind::Identifier) {
            const Token arrow = lexer_.next({LexicalGoal::Div});
            result = arrow.kind == TokenKind::Arrow &&
                     !arrow.precededByLineTerminator;
        } else if (next.kind == TokenKind::LeftParen) {
            result = scanArrowAfterParen();
        }
    }
    lexer_.restore(state);
    return result;
}

bool Parser::parenthesizedArrowAhead() {
    const LexerState state = lexer_.save();
    const bool result = scanArrowAfterParen();
    lexer_.restore(state);
    return result;
}

bool Parser::scanArrowAfterParen() {
    // 调用时 lexer_ 已越过 '('，只需找到配对的 ')' 再看下一个 token。
    int depth = 1;
    while (true) {
        const Token token = lexer_.next({LexicalGoal::Div});
        if (token.kind == TokenKind::EndOfInput ||
            token.kind == TokenKind::Illegal) {
            return false;
        }
        if (token.kind == TokenKind::LeftParen) {
            ++depth;
        } else if (token.kind == TokenKind::RightParen) {
            if (--depth == 0) {
                const Token arrow = lexer_.next({LexicalGoal::Div});
                return arrow.kind == TokenKind::Arrow &&
                       !arrow.precededByLineTerminator;
            }
        }
    }
}

NodePtr Parser::parseArrowFunction() {
    const SourceLocation start = current_.start;
    const bool async = at(TokenKind::Identifier) && current_.text == "async" &&
                       !current_.hasEscape;
    if (async) advance();  // 'async'

    NodeList params;
    // 形参上下文：async 箭头为 [+Await]；[Yield] 从外层继承（箭头不新增）。
    const bool savedAsync = inAsync_;
    const bool savedGenerator = inGenerator_;
    if (async) inAsync_ = true;
    if (at(TokenKind::LeftParen)) {
        if (!parseFormalParameters(params)) {
            inAsync_ = savedAsync;
            inGenerator_ = savedGenerator;
            return nullptr;
        }
    } else {
        NodePtr param = parseBindingIdentifier();
        if (param == nullptr) {
            inAsync_ = savedAsync;
            inGenerator_ = savedGenerator;
            return nullptr;
        }
        params.push_back(std::move(param));
    }

    if (at(TokenKind::Arrow) && current_.precededByLineTerminator) {
        error(current_.start, "Line terminator before '=>'");
        inAsync_ = savedAsync;
        inGenerator_ = savedGenerator;
        return nullptr;
    }
    if (!expect(TokenKind::Arrow, "'=>'")) {
        inAsync_ = savedAsync;
        inGenerator_ = savedGenerator;
        return nullptr;
    }

    // 箭头函数体是 ~Await（ConciseBody[~Await]）：class 静态块的 +Await
    // 只作用于箭头形参，不穿透到函数体。
    const bool savedStaticBlock = inStaticBlock_;
    inAsync_ = async;
    inGenerator_ = false;
    inStaticBlock_ = false;

    NodePtr body;
    bool expression = false;
    if (at(TokenKind::LeftBrace)) {
        body = parseFunctionBody();
        if (body == nullptr) {
            inAsync_ = savedAsync;
            inGenerator_ = savedGenerator;
            inStaticBlock_ = savedStaticBlock;
            return nullptr;
        }
        rescan(LexicalGoal::Div);
    } else {
        // 表达式体是新函数上下文，形参深度不再约束其内部表达式。
        const int savedFormalDepth = formalParameterDepth_;
        formalParameterDepth_ = 0;
        body = parseAssignmentExpression();
        formalParameterDepth_ = savedFormalDepth;
        if (body == nullptr) {
            inAsync_ = savedAsync;
            inGenerator_ = savedGenerator;
            inStaticBlock_ = savedStaticBlock;
            return nullptr;
        }
        expression = true;
    }

    inAsync_ = savedAsync;
    inGenerator_ = savedGenerator;
    inStaticBlock_ = savedStaticBlock;

    return std::make_unique<ArrowFunctionExpression>(
        rangeFrom(start), std::move(params), std::move(body), async, expression);
}

NodePtr Parser::parseAssignmentExpression() {
    if (inGenerator_ && at(TokenKind::Identifier) &&
        current_.text == "yield") {
        return parseYieldExpression();
    }
    if (isArrowFunctionStart()) return parseArrowFunction();

    NodePtr left = parseConditionalExpression();
    if (left == nullptr) return nullptr;

    AssignmentOperator op;
    if (!assignmentOperator(current_.kind, op)) return left;

    // 解构赋值左侧先按字面量解析，再重解释为模式；复合赋值仍只接受简单目标。
    // 括号包裹的字面量不是合法赋值目标（AssignmentTargetType of
    // ParenthesizedExpression 仍为 invalid），不能重解释为模式。
    if (op == AssignmentOperator::Assign && !left->isParenthesized() &&
        (left->kind() == NodeKind::ArrayExpression ||
         left->kind() == NodeKind::ObjectExpression)) {
        left = convertToAssignmentPattern(std::move(left));
        if (left == nullptr) return nullptr;
    } else if (!isSimpleAssignmentTarget(left.get()) ||
               (left->kind() == NodeKind::CallExpression &&
                (op == AssignmentOperator::LogicalAnd ||
                 op == AssignmentOperator::LogicalOr ||
                 op == AssignmentOperator::Nullish))) {
        // 逻辑赋值要求 AssignmentTargetType 为 simple；Annex B 的 web-compat
        // （调用表达式）不是 simple，故任何模式下都是早期错误。
        error(left->range().start, "Invalid assignment target");
        return nullptr;
    }

    const SourceLocation start = left->range().start;
    advance();
    NodePtr right = parseAssignmentExpression();
    if (right == nullptr) return nullptr;

    return std::make_unique<AssignmentExpression>(
        rangeFrom(start), op, std::move(left), std::move(right));
}

NodePtr Parser::parseYieldExpression() {
    const SourceLocation start = current_.start;
    if (formalParameterDepth_ > 0) {
        error(start, "Yield expression not allowed in formal parameters");
        return nullptr;
    }
    advance();  // 'yield'

    bool delegate = false;
    // `yield` 与 `*` 之间不允许换行（§15.5.5）；换行按 ASI 结束 yield 表达式。
    if (at(TokenKind::Star) && !current_.precededByLineTerminator) {
        delegate = true;
        advance();
    }

    NodePtr argument;
    if (delegate) {
        argument = parseAssignmentExpression();
        if (argument == nullptr) return nullptr;
    } else if (!current_.precededByLineTerminator &&
               canStartExpression(current_.kind)) {
        argument = parseAssignmentExpression();
        if (argument == nullptr) return nullptr;
    }

    return std::make_unique<YieldExpression>(rangeFrom(start),
                                             std::move(argument), delegate);
}

NodePtr Parser::parseConditionalExpression() {
    NodePtr test = parseLogicalExpression(1);
    if (test == nullptr) return nullptr;

    if (!match(TokenKind::Question)) return test;

    const SourceLocation start = test->range().start;
    // ConditionalExpression 的真分支是 AssignmentExpression[+In]：即使处于
    // for 头部等 [~In] 上下文，也允许 `in` 运算符（§13.14 语法）。
    const bool savedAllowIn = allowIn_;
    allowIn_ = true;
    NodePtr consequent = parseAssignmentExpression();
    allowIn_ = savedAllowIn;
    if (consequent == nullptr) return nullptr;
    if (!expect(TokenKind::Colon, "':'")) return nullptr;
    NodePtr alternate = parseAssignmentExpression();
    if (alternate == nullptr) return nullptr;

    return std::make_unique<ConditionalExpression>(
        rangeFrom(start), std::move(test), std::move(consequent),
        std::move(alternate));
}

NodePtr Parser::parseLogicalExpression(int minPrecedence) {
    NodePtr left = parseBinaryExpression(1);
    if (left == nullptr) return nullptr;

    while (true) {
        LogicalOperatorInfo info{};
        if (!logicalOperator(current_.kind, info)) break;
        if (info.precedence < minPrecedence) break;

        const SourceLocation start = left->range().start;
        advance();

        NodePtr right = parseLogicalExpression(info.precedence + 1);
        if (right == nullptr) return nullptr;

        // ?? 不能与 || / && 直接混用；括号包裹的子树不算混用。
        if (info.op == LogicalOperator::Nullish) {
            if (isUnparenthesizedLogical(left.get(), LogicalOperator::And) ||
                isUnparenthesizedLogical(left.get(), LogicalOperator::Or) ||
                isUnparenthesizedLogical(right.get(), LogicalOperator::And) ||
                isUnparenthesizedLogical(right.get(), LogicalOperator::Or)) {
                error(start,
                      "Cannot mix nullish coalescing with '||' or '&&' without parentheses");
                return nullptr;
            }
        } else {
            if (isUnparenthesizedLogical(left.get(), LogicalOperator::Nullish) ||
                isUnparenthesizedLogical(right.get(),
                                         LogicalOperator::Nullish)) {
                error(start,
                      "Cannot mix nullish coalescing with '||' or '&&' without parentheses");
                return nullptr;
            }
        }

        left = std::make_unique<LogicalExpression>(
            rangeFrom(start), info.op, std::move(left), std::move(right));
    }
    return left;
}

NodePtr Parser::parseBinaryExpression(int minPrecedence) {
    NodePtr left;
    if (at(TokenKind::PrivateIdentifier)) {
        // PrivateIdentifier 只能作为 `#x in obj` 的左操作数（§13.10.1）。
        const SourceLocation start = current_.start;
        std::string name = current_.text;
        advance();
        if (!allowIn_ || !at(TokenKind::In)) {
            error(start, "Private identifier is only valid in '#x in obj'");
            return nullptr;
        }
        left = std::make_unique<PrivateIdentifier>(rangeFrom(start),
                                                   std::move(name));
    } else {
        left = parseUnaryExpression();
    }
    if (left == nullptr) return nullptr;

    while (true) {
        BinaryOperatorInfo info{};
        if (!binaryOperator(current_.kind, info)) break;
        if (info.op == BinaryOperator::In && !allowIn_) break;
        if (info.precedence < minPrecedence) break;

        // ExponentiationExpression 的左操作数必须是 UpdateExpression：
        // `-a ** b` / `!a ** b` / `await a ** b` 等是早期错误（§13.15.1）。
        // 括号包裹的一元表达式（`(-a) ** b`）仍是合法 UpdateExpression。
        if (info.op == BinaryOperator::Exponentiate &&
            !left->isParenthesized() &&
            (left->kind() == NodeKind::UnaryExpression ||
             left->kind() == NodeKind::AwaitExpression)) {
            error(left->range().start,
                  "Unary expression cannot be the left operand of '**'");
            return nullptr;
        }

        const SourceLocation start = left->range().start;
        advance();

        // 左结合：右侧要求更高优先级；右结合（**）用当前优先级。
        const int nextPrecedence =
            info.rightAssociative ? info.precedence : info.precedence + 1;
        NodePtr right = parseBinaryExpression(nextPrecedence);
        if (right == nullptr) return nullptr;

        left = std::make_unique<BinaryExpression>(
            rangeFrom(start), info.op, std::move(left), std::move(right));
    }
    return left;
}

NodePtr Parser::parseUnaryExpression() {
    // 转义的 await（如 \u0061wait）不是关键字，不能构成 await 表达式。
    if (inAsync_ && at(TokenKind::Identifier) && current_.text == "await" &&
        !current_.hasEscape) {
        return parseAwaitExpression();
    }

    UnaryOperator op;
    if (unaryOperator(current_.kind, op)) {
        const SourceLocation start = current_.start;
        advance();
        NodePtr argument = parseUnaryExpression();
        if (argument == nullptr) return nullptr;
        return std::make_unique<UnaryExpression>(
            rangeFrom(start), op, std::move(argument));
    }
    return parseUpdateExpression();
}

NodePtr Parser::parseAwaitExpression() {
    const SourceLocation start = current_.start;
    if (formalParameterDepth_ > 0) {
        error(start, "Await expression not allowed in formal parameters");
        return nullptr;
    }
    advance();  // 'await'
    NodePtr argument = parseUnaryExpression();
    if (argument == nullptr) return nullptr;
    return std::make_unique<AwaitExpression>(rangeFrom(start),
                                             std::move(argument));
}

NodePtr Parser::parseUpdateExpression() {
    UpdateOperator op;
    if (updateOperator(current_.kind, op)) {
        // 前缀 ++/-- 的操作数是 UnaryExpression。
        const SourceLocation start = current_.start;
        advance();
        NodePtr argument = parseUnaryExpression();
        if (argument == nullptr) return nullptr;
        return std::make_unique<UpdateExpression>(
            rangeFrom(start), op, true, std::move(argument));
    }

    NodePtr argument = parseLeftHandSideExpression();
    if (argument == nullptr) return nullptr;

    // 后缀 ++/-- 不能跨行终止符（ASI 会把 ++/-- 留给下一条语句）。
    if (updateOperator(current_.kind, op) &&
        !current_.precededByLineTerminator) {
        const SourceLocation start = argument->range().start;
        advance();
        return std::make_unique<UpdateExpression>(
            rangeFrom(start), op, false, std::move(argument));
    }
    return argument;
}

NodePtr Parser::parseLeftHandSideExpression() {
    if (at(TokenKind::New)) return parseNewExpression();

    bool optionalChain = false;
    NodePtr expression = parseCallExpression(optionalChain);
    if (expression == nullptr) return nullptr;
    if (optionalChain) {
        return std::make_unique<ChainExpression>(expression->range(),
                                                 std::move(expression));
    }
    return expression;
}

NodePtr Parser::parseMemberExpression(bool& optionalChain) {
    const SourceLocation start = current_.start;
    NodePtr object = parsePrimaryExpression();
    if (object == nullptr) return nullptr;

    while (true) {
        if (at(TokenKind::QuestionDot)) {
            const Token next = peek();
            if (isIdentifierName(next.kind) ||
                next.kind == TokenKind::LeftBracket ||
                next.kind == TokenKind::PrivateIdentifier) {
                optionalChain = true;
                advance();  // '?.'
                object = parseMemberSuffix(std::move(object), start, true);
                if (object == nullptr) return nullptr;
                continue;
            }
            // '?.' 后是 '('：调用后缀，交给 parseCallSuffix。
            break;
        }
        if (at(TokenKind::NoSubstitutionTemplate) ||
            at(TokenKind::TemplateHead)) {
            object = parseTaggedTemplateExpression(std::move(object), start);
            if (object == nullptr) return nullptr;
            continue;
        }
        if (at(TokenKind::Dot) || at(TokenKind::LeftBracket)) {
            object = parseMemberSuffix(std::move(object), start);
            if (object == nullptr) return nullptr;
            continue;
        }
        break;
    }
    return object;
}

NodePtr Parser::parseCallExpression(bool& optionalChain) {
    const SourceLocation start = current_.start;
    NodePtr callee = parseMemberExpression(optionalChain);
    if (callee == nullptr) return nullptr;
    return parseCallSuffix(std::move(callee), start, optionalChain);
}

NodePtr Parser::parseNewExpression() {
    const SourceLocation start = current_.start;
    advance();  // 'new'

    if (at(TokenKind::Dot)) {
        NodePtr meta = parseMetaProperty("new", "target",
                                         SourceRange{start, previousEnd_});
        if (meta == nullptr) return nullptr;
        bool optionalChain = false;
        meta = parseCallSuffix(std::move(meta), start, optionalChain);
        if (meta == nullptr) return nullptr;
        if (optionalChain) {
            return std::make_unique<ChainExpression>(meta->range(),
                                                     std::move(meta));
        }
        return meta;
    }

    bool optionalChain = false;
    NodePtr callee = at(TokenKind::New)
                         ? parseNewExpression()
                         : parseMemberExpression(optionalChain);
    if (callee == nullptr) return nullptr;
    if (optionalChain) {
        error(callee->range().start,
              "Invalid optional chain in new expression");
        return nullptr;
    }
    // ImportCall 是 CallExpression，不能作为 new 的成员表达式（§13.3.5）。
    // 成员链最左端若是未加括号的 import()，整条链也不是 MemberExpression。
    // 括号包裹时是 PrimaryExpression，语法合法，交由运行时判定。
    const Node* base = callee.get();
    while (base->kind() == NodeKind::MemberExpression) {
        base = static_cast<const MemberExpression&>(*base).object.get();
        if (base == nullptr) break;
    }
    if (base != nullptr && base->kind() == NodeKind::ImportExpression &&
        !base->isParenthesized()) {
        error(base->range().start, "Cannot use new with import()");
        return nullptr;
    }

    NodeList arguments;
    if (at(TokenKind::LeftParen) && !parseArguments(arguments)) {
        return nullptr;
    }

    NodePtr expression = std::make_unique<NewExpression>(
        rangeFrom(start), std::move(callee), std::move(arguments));
    // new Foo().bar / new Foo()()：new 表达式之后仍可继续成员与调用后缀。
    expression = parseCallSuffix(std::move(expression), start, optionalChain);
    if (expression == nullptr) return nullptr;
    if (optionalChain) {
        return std::make_unique<ChainExpression>(expression->range(),
                                                 std::move(expression));
    }
    return expression;
}

NodePtr Parser::parseMetaProperty(std::string metaName,
                                  std::string propertyName,
                                  SourceRange metaRange) {
    if (!expect(TokenKind::Dot, "'.'")) return nullptr;
    if (!at(TokenKind::Identifier) || current_.text != propertyName) {
        error(current_.start, "Expected '" + propertyName + "'");
        return nullptr;
    }
    // 元属性关键字不得含转义（如 new.t\u0061rget）。
    if (current_.hasEscape) {
        error(current_.start,
              "Keyword must not contain escaped characters");
        return nullptr;
    }
    NodePtr property = parseIdentifierName();
    if (property == nullptr) return nullptr;

    NodePtr meta =
        std::make_unique<Identifier>(metaRange, std::move(metaName));
    return std::make_unique<MetaProperty>(rangeFrom(metaRange.start),
                                          std::move(meta),
                                          std::move(property));
}

NodePtr Parser::parseImportExpression(SourceLocation start) {
    if (!expect(TokenKind::LeftParen, "'('")) return nullptr;

    NodePtr source = parseAssignmentExpression();
    if (source == nullptr) return nullptr;

    NodePtr options;
    if (match(TokenKind::Comma)) {
        options = parseAssignmentExpression();
        if (options == nullptr) return nullptr;
    }

    if (!expect(TokenKind::RightParen, "')'")) return nullptr;
    return std::make_unique<ImportExpression>(rangeFrom(start),
                                              std::move(source),
                                              std::move(options));
}

NodePtr Parser::parseMemberSuffix(NodePtr object, SourceLocation start,
                                  bool optional) {
    if (optional) {
        // '?.' 之后：IdentifierName / [expr] / #private
        if (at(TokenKind::LeftBracket)) {
            advance();
            NodePtr property = parseExpression();
            if (property == nullptr) return nullptr;
            if (!expect(TokenKind::RightBracket, "']'")) return nullptr;
            return std::make_unique<MemberExpression>(
                rangeFrom(start), std::move(object), std::move(property), true,
                true);
        }
        if (at(TokenKind::PrivateIdentifier)) {
            const SourceLocation propertyStart = current_.start;
            std::string name = current_.text;
            advance();
            NodePtr property = std::make_unique<PrivateIdentifier>(
                rangeFrom(propertyStart), std::move(name));
            return std::make_unique<MemberExpression>(
                rangeFrom(start), std::move(object), std::move(property), false,
                true);
        }
        NodePtr property = parseIdentifierName();
        if (property == nullptr) return nullptr;
        return std::make_unique<MemberExpression>(
            rangeFrom(start), std::move(object), std::move(property), false,
            true);
    }

    if (at(TokenKind::Dot)) {
        advance();
        NodePtr property;
        if (at(TokenKind::PrivateIdentifier)) {
            const SourceLocation propertyStart = current_.start;
            std::string name = current_.text;
            advance();
            property = std::make_unique<PrivateIdentifier>(
                rangeFrom(propertyStart), std::move(name));
        } else {
            property = parseIdentifierName();
        }
        if (property == nullptr) return nullptr;
        return std::make_unique<MemberExpression>(
            rangeFrom(start), std::move(object), std::move(property), false);
    }

    if (at(TokenKind::LeftBracket)) {
        advance();
        NodePtr property = parseExpression();
        if (property == nullptr) return nullptr;
        if (!expect(TokenKind::RightBracket, "']'")) return nullptr;
        return std::make_unique<MemberExpression>(
            rangeFrom(start), std::move(object), std::move(property), true);
    }

    return object;
}

NodePtr Parser::parseCallSuffix(NodePtr callee, SourceLocation start,
                                bool& optionalChain) {
    while (true) {
        if (at(TokenKind::QuestionDot)) {
            optionalChain = true;
            advance();  // '?.'
            if (at(TokenKind::LeftParen)) {
                NodeList arguments;
                if (!parseArguments(arguments)) return nullptr;
                callee = std::make_unique<CallExpression>(
                    rangeFrom(start), std::move(callee), std::move(arguments),
                    true);
                continue;
            }
            callee = parseMemberSuffix(std::move(callee), start, true);
            if (callee == nullptr) return nullptr;
            continue;
        }
        if (at(TokenKind::LeftParen)) {
            NodeList arguments;
            if (!parseArguments(arguments)) return nullptr;
            callee = std::make_unique<CallExpression>(
                rangeFrom(start), std::move(callee), std::move(arguments));
            continue;
        }
        if (at(TokenKind::Dot) || at(TokenKind::LeftBracket)) {
            callee = parseMemberSuffix(std::move(callee), start);
            if (callee == nullptr) return nullptr;
            continue;
        }
        if (at(TokenKind::NoSubstitutionTemplate) ||
            at(TokenKind::TemplateHead)) {
            callee = parseTaggedTemplateExpression(std::move(callee), start);
            if (callee == nullptr) return nullptr;
            continue;
        }
        break;
    }
    return callee;
}

bool Parser::parseArguments(NodeList& arguments) {
    if (!expect(TokenKind::LeftParen, "'('")) return false;
    if (match(TokenKind::RightParen)) return true;

    while (true) {
        // 参数之间用逗号分隔，因此每个参数只解析到赋值表达式，不能吞掉逗号。
        NodePtr argument;
        if (at(TokenKind::Ellipsis)) {
            argument = parseSpreadElement();
        } else {
            argument = parseAssignmentExpression();
        }
        if (argument == nullptr) return false;
        arguments.push_back(std::move(argument));

        if (!match(TokenKind::Comma)) break;
        if (at(TokenKind::RightParen)) break;  // 尾随逗号
    }

    return expect(TokenKind::RightParen, "')'");
}

NodePtr Parser::parseIdentifierName() {
    if (!isIdentifierName(current_.kind)) {
        error(current_.start, "Expected property name");
        return nullptr;
    }
    const SourceLocation start = current_.start;
    std::string name = current_.text;
    advance();
    return std::make_unique<Identifier>(rangeFrom(start), std::move(name));
}

NodePtr Parser::parseModuleExportName() {
    if (at(TokenKind::StringLiteral)) return parseStringLiteral();
    return parseIdentifierName();
}

NodePtr Parser::parsePrimaryExpression() {
    // async function 表达式（async 与 function 之间不允许行终止符）。
    if (at(TokenKind::Identifier) && current_.text == "async" &&
        !current_.hasEscape) {
        const Token next = peek();
        if (next.kind == TokenKind::Function &&
            !next.precededByLineTerminator) {
            return parseFunctionExpression(true);
        }
    }

    switch (current_.kind) {
        case TokenKind::Identifier:
            // await/yield 在对应上下文中不能作 IdentifierReference；
            // 合法的 await/yield 表达式已在 parseUnary/parseAssignment 处理。
            if ((inAsync_ && current_.text == "await") ||
                (inStaticBlock_ && current_.text == "await") ||
                (inGenerator_ && current_.text == "yield")) {
                error(current_.start, "'" + current_.text +
                                          "' is not a valid identifier here");
                return nullptr;
            }
            return parseIdentifier();
        case TokenKind::This:
            return parseThisExpression();
        case TokenKind::Super:
            return parseSuperExpression();
        case TokenKind::Function:
            return parseFunctionExpression(false);
        case TokenKind::Class:
            return parseClassExpression();
        case TokenKind::Import: {
            const SourceLocation start = current_.start;
            advance();  // 'import'
            if (at(TokenKind::Dot)) {
                return parseMetaProperty("import", "meta",
                                         SourceRange{start, previousEnd_});
            }
            if (at(TokenKind::LeftParen)) {
                return parseImportExpression(start);
            }
            error(start, "Expected import.meta or import(...)");
            return nullptr;
        }
        case TokenKind::NumericLiteral:
            return parseNumericLiteral();
        case TokenKind::BigIntLiteral:
            return parseBigIntLiteral();
        case TokenKind::StringLiteral:
            return parseStringLiteral();
        case TokenKind::True:
        case TokenKind::False:
            return parseBooleanLiteral();
        case TokenKind::Null:
            return parseNullLiteral();
        case TokenKind::RegularExpressionLiteral:
            return parseRegExpLiteral();
        case TokenKind::NoSubstitutionTemplate:
        case TokenKind::TemplateHead:
            return parseTemplateLiteral();
        case TokenKind::LeftBracket:
            return parseArrayExpression();
        case TokenKind::LeftBrace:
            return parseObjectExpression();
        case TokenKind::Slash:
        case TokenKind::SlashAssign:
            // 当前 `/` 是按除法目标扫出来的，进入表达式起始位置后重扫为正则。
            rescan(LexicalGoal::RegExp);
            if (at(TokenKind::RegularExpressionLiteral)) {
                return parseRegExpLiteral();
            }
            error(current_.start, "Expected regular expression literal");
            return nullptr;
        case TokenKind::LeftParen: {
            const SourceLocation start = current_.start;
            advance();
            // 括号重置 for 头部的 [~In] 限制。
            const bool savedAllowIn = allowIn_;
            allowIn_ = true;
            NodePtr expression = parseExpression();
            allowIn_ = savedAllowIn;
            if (expression == nullptr) return nullptr;
            if (!expect(TokenKind::RightParen, "')'")) return nullptr;
            expression->setRange(rangeFrom(start));
            expression->setParenthesized(true);
            return expression;
        }
        default:
            error(current_.start, "Unexpected token in expression");
            return nullptr;
    }
}

NodePtr Parser::parseThisExpression() {
    const SourceLocation start = current_.start;
    advance();  // 'this'
    return std::make_unique<ThisExpression>(rangeFrom(start));
}

NodePtr Parser::parseIdentifier() {
    if (!at(TokenKind::Identifier)) {
        error(current_.start, "Expected identifier");
        return nullptr;
    }
    // 含转义的保留字仍是保留字，不能作 Identifier（§12.1）。
    if (current_.hasEscape && isReservedWord(current_.text)) {
        error(current_.start,
              "'" + current_.text + "' is a reserved word");
        return nullptr;
    }
    const SourceLocation start = current_.start;
    std::string name = current_.text;
    advance();
    return std::make_unique<Identifier>(rangeFrom(start), std::move(name));
}

NodePtr Parser::parseNumericLiteral() {
    const SourceLocation start = current_.start;
    const double value = current_.numberValue;
    const bool legacyLeadingZero = current_.legacyLeadingZero;
    advance();
    return std::make_unique<NumericLiteral>(rangeFrom(start), value,
                                            legacyLeadingZero);
}

NodePtr Parser::parseBigIntLiteral() {
    const SourceLocation start = current_.start;
    std::string digits = current_.text;
    const int radix = current_.numericRadix;
    advance();
    return std::make_unique<BigIntLiteral>(rangeFrom(start), std::move(digits),
                                           radix);
}

NodePtr Parser::parseStringLiteral() {
    const SourceLocation start = current_.start;
    std::string value = current_.text;
    const bool legacyOctalEscape = current_.legacyOctalEscape;
    const bool legacyEightOrNine = current_.legacyEightOrNine;
    advance();
    return std::make_unique<StringLiteral>(rangeFrom(start), std::move(value),
                                           legacyOctalEscape,
                                           legacyEightOrNine);
}

NodePtr Parser::parseBooleanLiteral() {
    const SourceLocation start = current_.start;
    const bool value = at(TokenKind::True);
    advance();
    return std::make_unique<BooleanLiteral>(rangeFrom(start), value);
}

NodePtr Parser::parseNullLiteral() {
    const SourceLocation start = current_.start;
    advance();
    return std::make_unique<NullLiteral>(rangeFrom(start));
}

NodePtr Parser::parseRegExpLiteral() {
    const SourceLocation start = current_.start;
    std::string pattern = current_.text;
    std::string flags = current_.regexFlags;
    advance();
    return std::make_unique<RegExpLiteral>(rangeFrom(start), std::move(pattern),
                                           std::move(flags));
}

NodePtr Parser::parseTemplateLiteral(bool tagged) {
    const SourceLocation start = current_.start;
    NodeList quasis;
    NodeList expressions;

    auto makeElement = [&](SourceLocation elementStart) {
        std::string cooked = current_.text;
        std::string raw = templateRawFromLexeme(current_.lexeme);
        bool cookedValid = !current_.invalidTemplateEscape;
        if (!tagged && !cookedValid) {
            error(elementStart, "Invalid escape sequence in template literal");
        }
        return std::make_unique<TemplateElement>(
            rangeFrom(elementStart), std::move(cooked), std::move(raw),
            cookedValid);
    };

    if (at(TokenKind::NoSubstitutionTemplate)) {
        const SourceLocation elementStart = current_.start;
        auto element = makeElement(elementStart);
        bool cookedValid = element->cookedValid;
        quasis.push_back(std::move(element));
        advance();
        if (!tagged && !cookedValid) return nullptr;
        return std::make_unique<TemplateLiteral>(
            rangeFrom(start), std::move(quasis), std::move(expressions));
    }

    if (!at(TokenKind::TemplateHead)) {
        error(current_.start, "Expected template literal");
        return nullptr;
    }

    {
        const SourceLocation elementStart = current_.start;
        quasis.push_back(makeElement(elementStart));
        advance(LexicalGoal::RegExp);
    }

    while (true) {
        // 模板替换表达式是完整的 Expression，不受外层 [~In] 影响。
        const bool savedAllowIn = allowIn_;
        allowIn_ = true;
        NodePtr expression = parseExpression();
        allowIn_ = savedAllowIn;
        if (expression == nullptr) return nullptr;
        expressions.push_back(std::move(expression));

        if (!at(TokenKind::RightBrace)) {
            error(current_.start, "Expected '}' in template literal");
            return nullptr;
        }
        rescan(LexicalGoal::TemplateContinuation);

        if (at(TokenKind::TemplateMiddle)) {
            const SourceLocation elementStart = current_.start;
            quasis.push_back(makeElement(elementStart));
            advance(LexicalGoal::RegExp);
            continue;
        }
        if (at(TokenKind::TemplateTail)) {
            const SourceLocation elementStart = current_.start;
            quasis.push_back(makeElement(elementStart));
            advance();
            break;
        }

        error(current_.start, "Expected template continuation");
        return nullptr;
    }

    if (!tagged) {
        for (const NodePtr& element : quasis) {
            if (static_cast<const TemplateElement&>(*element).cookedValid) {
                continue;
            }
            error(element->range().start,
                  "Invalid escape sequence in template literal");
            return nullptr;
        }
    }

    return std::make_unique<TemplateLiteral>(
        rangeFrom(start), std::move(quasis), std::move(expressions));
}

NodePtr Parser::parseTaggedTemplateExpression(NodePtr tag,
                                              SourceLocation start) {
    NodePtr quasi = parseTemplateLiteral(true);
    if (quasi == nullptr) return nullptr;
    return std::make_unique<TaggedTemplateExpression>(
        rangeFrom(start), std::move(tag), std::move(quasi));
}

NodePtr Parser::parseArrayExpression() {
    const SourceLocation start = current_.start;
    if (!expect(TokenKind::LeftBracket, "'['")) return nullptr;

    // 数组字面量内部是完整 Expression，不受 for 头部 [~In] 限制。
    const bool savedAllowIn = allowIn_;
    allowIn_ = true;
    NodeList elements;
    bool trailingCommaAfterSpread = false;
    while (!at(TokenKind::RightBracket) && !at(TokenKind::EndOfInput)) {
        if (at(TokenKind::Comma)) {
            // elision：连续逗号之间的空位用空指针表示。
            elements.push_back(nullptr);
            advance();
            continue;
        }

        NodePtr element;
        if (at(TokenKind::Ellipsis)) {
            element = parseSpreadElement();
        } else {
            element = parseAssignmentExpression();
        }
        if (element == nullptr) {
            allowIn_ = savedAllowIn;
            return nullptr;
        }
        const bool isSpread = element->kind() == NodeKind::SpreadElement;
        elements.push_back(std::move(element));

        if (!match(TokenKind::Comma)) break;
        if (isSpread && at(TokenKind::RightBracket)) {
            trailingCommaAfterSpread = true;
            break;
        }
    }

    allowIn_ = savedAllowIn;
    if (!expect(TokenKind::RightBracket, "']'")) return nullptr;
    auto array = std::make_unique<ArrayExpression>(rangeFrom(start),
                                                   std::move(elements));
    array->trailingCommaAfterSpread = trailingCommaAfterSpread;
    return array;
}

NodePtr Parser::parseObjectExpression() {
    const SourceLocation start = current_.start;
    if (!expect(TokenKind::LeftBrace, "'{'")) return nullptr;

    // 对象字面量内部是完整 Expression，不受 for 头部 [~In] 限制。
    const bool savedAllowIn = allowIn_;
    allowIn_ = true;
    NodeList properties;
    bool trailingCommaAfterSpread = false;
    while (!at(TokenKind::RightBrace) && !at(TokenKind::EndOfInput)) {
        NodePtr property;
        if (at(TokenKind::Ellipsis)) {
            property = parseSpreadElement();
        } else {
            property = parseProperty();
        }
        if (property == nullptr) {
            allowIn_ = savedAllowIn;
            return nullptr;
        }
        const bool isSpread = property->kind() == NodeKind::SpreadElement;
        properties.push_back(std::move(property));

        if (!match(TokenKind::Comma)) break;
        if (isSpread && at(TokenKind::RightBrace)) {
            trailingCommaAfterSpread = true;
            break;
        }
    }

    allowIn_ = savedAllowIn;
    if (!expect(TokenKind::RightBrace, "'}'")) return nullptr;
    auto object = std::make_unique<ObjectExpression>(rangeFrom(start),
                                                     std::move(properties));
    object->trailingCommaAfterSpread = trailingCommaAfterSpread;
    return object;
}

NodePtr Parser::parsePropertyKey(bool& computed, bool& identifierKey) {
    computed = false;
    identifierKey = false;

    if (at(TokenKind::LeftBracket)) {
        computed = true;
        advance();  // '['
        // ComputedPropertyName 内的 `in` 不受外层 for 初始化子句的 [~In] 影响。
        const bool savedAllowIn = allowIn_;
        allowIn_ = true;
        NodePtr key = parseAssignmentExpression();
        allowIn_ = savedAllowIn;
        if (key == nullptr) return nullptr;
        if (!expect(TokenKind::RightBracket, "']'")) return nullptr;
        return key;
    }
    if (at(TokenKind::StringLiteral)) return parseStringLiteral();
    if (at(TokenKind::NumericLiteral)) return parseNumericLiteral();
    if (at(TokenKind::BigIntLiteral)) return parseBigIntLiteral();

    // 非计算键可以是任意 IdentifierName（含保留字）。
    identifierKey = at(TokenKind::Identifier);
    return parseIdentifierName();
}

NodePtr Parser::parseMethodProperty(SourceLocation start, bool async,
                                    bool generator,
                                    PropertyKind propertyKind) {
    bool computed = false;
    bool identifierKey = false;
    NodePtr key = parsePropertyKey(computed, identifierKey);
    if (key == nullptr) return nullptr;
    return parseMethodPropertyWithKey(start, std::move(key), computed, async,
                                      generator, propertyKind);
}

NodePtr Parser::parseMethodPropertyWithKey(SourceLocation start, NodePtr key,
                                           bool computed, bool async,
                                           bool generator,
                                           PropertyKind propertyKind) {
    // 形参同样处于 [+Yield]/[+Await] 上下文：await/yield 不能作绑定标识符。
    // 方法形参/函数体是 ~Await，class 静态块的 +Await 不穿透。
    const bool savedAsync = inAsync_;
    const bool savedGenerator = inGenerator_;
    const bool savedStaticBlock = inStaticBlock_;
    inAsync_ = async;
    inGenerator_ = generator;
    inStaticBlock_ = false;
    NodeList params;
    if (!parseFormalParameters(params)) {
        inAsync_ = savedAsync;
        inGenerator_ = savedGenerator;
        inStaticBlock_ = savedStaticBlock;
        return nullptr;
    }
    // 访问器形参约束：get 无参；set 恰好一个非 rest 形参（允许默认值）。
    if ((propertyKind == PropertyKind::Get && !params.empty()) ||
        (propertyKind == PropertyKind::Set &&
         (params.size() != 1 ||
          params.front()->kind() == NodeKind::RestElement))) {
        error(start, propertyKind == PropertyKind::Get
                         ? "Getter must not have parameters"
                         : "Setter must have exactly one parameter");
        inAsync_ = savedAsync;
        inGenerator_ = savedGenerator;
        inStaticBlock_ = savedStaticBlock;
        return nullptr;
    }
    NodePtr body = parseFunctionBody();
    inAsync_ = savedAsync;
    inGenerator_ = savedGenerator;
    inStaticBlock_ = savedStaticBlock;
    if (body == nullptr) return nullptr;
    rescan(LexicalGoal::Div);

    auto function = std::make_unique<FunctionExpression>(
        rangeFrom(start), nullptr, std::move(params), std::move(body), async,
        generator);
    function->isMethod = true;
    return std::make_unique<Property>(rangeFrom(start), std::move(key),
                                      std::move(function), computed, false,
                                      true, propertyKind);
}

NodePtr Parser::parseProperty() {
    const SourceLocation start = current_.start;

    // 生成器方法：*key() {}
    if (at(TokenKind::Star)) {
        advance();
        return parseMethodProperty(start, false, true, PropertyKind::Init);
    }

    // get/set 访问器：get key() {} / set key(v) {}
    if (at(TokenKind::Identifier) && !current_.hasEscape &&
        (current_.text == "get" || current_.text == "set")) {
        const Token next = peek();
        if (isPropertyNameStart(next.kind)) {
            const bool getter = current_.text == "get";
            advance();  // 'get' / 'set'
            return parseMethodProperty(start, false, false,
                                       getter ? PropertyKind::Get
                                              : PropertyKind::Set);
        }
    }

    // async 方法：async key() {} / async *key() {}
    if (at(TokenKind::Identifier) && current_.text == "async" &&
        !current_.hasEscape) {
        const Token next = peek();
        if (!next.precededByLineTerminator &&
            (next.kind == TokenKind::Star ||
             isPropertyNameStart(next.kind))) {
            advance();  // 'async'
            const bool generator = match(TokenKind::Star);
            return parseMethodProperty(start, true, generator,
                                       PropertyKind::Init);
        }
    }

    bool computed = false;
    bool identifierKey = false;
    // 含转义的保留字可作属性名，但不能作简写 IdentifierReference。
    const bool keyReservedEscaped =
        current_.hasEscape && isReservedWord(current_.text);
    NodePtr key = parsePropertyKey(computed, identifierKey);
    if (key == nullptr) return nullptr;

    if (match(TokenKind::Colon)) {
        NodePtr value = parseAssignmentExpression();
        if (value == nullptr) return nullptr;
        return std::make_unique<Property>(rangeFrom(start), std::move(key),
                                          std::move(value), computed, false);
    }

    // 方法简写：key() {}
    if (at(TokenKind::LeftParen)) {
        return parseMethodPropertyWithKey(start, std::move(key), computed,
                                          false, false, PropertyKind::Init);
    }

    // 简写 {a}：只有普通标识符可以简写，保留字/字面量键不行。
    // `{a = 1}` 先按 cover grammar 接受，只有转换为赋值模式时才合法。
    if (identifierKey && (at(TokenKind::Comma) || at(TokenKind::RightBrace) ||
                          at(TokenKind::Assign))) {
        if (keyReservedEscaped) {
            error(key->range().start, "Reserved word cannot be a binding");
            return nullptr;
        }
        const auto* identifier = static_cast<const Identifier*>(key.get());
        // await / yield 在对应上下文中不能作简写属性的 IdentifierReference。
        if ((inGenerator_ && identifier->name == "yield") ||
            (inAsync_ && identifier->name == "await") ||
            (inStaticBlock_ && identifier->name == "await")) {
            error(identifier->range().start,
                  "'" + identifier->name +
                      "' is not a valid identifier reference here");
            return nullptr;
        }
        const SourceLocation valueStart = identifier->range().start;
        NodePtr value = std::make_unique<Identifier>(identifier->range(),
                                                     identifier->name);
        if (match(TokenKind::Assign)) {
            NodePtr right = parseAssignmentExpression();
            if (right == nullptr) return nullptr;
            value = std::make_unique<AssignmentExpression>(
                rangeFrom(valueStart), AssignmentOperator::Assign,
                std::move(value), std::move(right));
        }
        return std::make_unique<Property>(rangeFrom(start), std::move(key),
                                          std::move(value), false, true);
    }

    error(current_.start, "Expected ':'");
    return nullptr;
}

// ---------------------------------------------------------------------------
// 模式
// ---------------------------------------------------------------------------

NodePtr Parser::parseBindingPattern() {
    if (at(TokenKind::LeftBrace)) return parseObjectPattern();
    if (at(TokenKind::LeftBracket)) return parseArrayPattern();
    return parseBindingIdentifier();
}

NodePtr Parser::parseBindingIdentifier() {
    // await / yield 在对应函数上下文中是保留字，不能作绑定标识符
    // （AsyncFunctionBody / GeneratorBody 的早期错误）。
    if (at(TokenKind::Identifier) &&
        ((inAsync_ && current_.text == "await") ||
         (inGenerator_ && current_.text == "yield"))) {
        error(current_.start,
              "'" + current_.text + "' is not a valid binding identifier here");
        return nullptr;
    }
    return parseIdentifier();
}

NodePtr Parser::parseBindingElement() {
    const SourceLocation start = current_.start;
    NodePtr target = parseBindingPattern();
    if (target == nullptr) return nullptr;

    if (match(TokenKind::Assign)) {
        NodePtr right = parseAssignmentExpression();
        if (right == nullptr) return nullptr;
        return std::make_unique<AssignmentPattern>(
            rangeFrom(start), std::move(target), std::move(right));
    }
    return target;
}

NodePtr Parser::parseObjectPattern() {
    const SourceLocation start = current_.start;
    if (!expect(TokenKind::LeftBrace, "'{'")) return nullptr;

    NodeList properties;
    while (!at(TokenKind::RightBrace) && !at(TokenKind::EndOfInput)) {
        if (at(TokenKind::Ellipsis)) {
            NodePtr rest = parseRestElement();
            if (rest == nullptr) return nullptr;
            const auto* restElement = static_cast<const RestElement*>(rest.get());
            if (restElement->argument->kind() != NodeKind::Identifier) {
                error(restElement->argument->range().start,
                      "Rest property must be an identifier");
                return nullptr;
            }
            properties.push_back(std::move(rest));
            if (at(TokenKind::Comma)) {
                error(current_.start, "Rest property must be last");
                return nullptr;
            }
            break;
        }

        NodePtr property = parseObjectPatternProperty();
        if (property == nullptr) return nullptr;
        properties.push_back(std::move(property));

        if (!match(TokenKind::Comma)) break;
    }

    if (!expect(TokenKind::RightBrace, "'}'")) return nullptr;
    return std::make_unique<ObjectPattern>(rangeFrom(start),
                                           std::move(properties));
}

NodePtr Parser::parseObjectPatternProperty() {
    const SourceLocation start = current_.start;

    bool computed = false;
    bool identifierKey = false;
    const bool keyReservedEscaped =
        current_.hasEscape && isReservedWord(current_.text);
    NodePtr key;

    if (at(TokenKind::LeftBracket)) {
        computed = true;
        advance();  // '['
        key = parseAssignmentExpression();
        if (key == nullptr) return nullptr;
        if (!expect(TokenKind::RightBracket, "']'")) return nullptr;
    } else if (at(TokenKind::StringLiteral)) {
        key = parseStringLiteral();
    } else if (at(TokenKind::NumericLiteral)) {
        key = parseNumericLiteral();
    } else if (at(TokenKind::BigIntLiteral)) {
        key = parseBigIntLiteral();
    } else {
        identifierKey = at(TokenKind::Identifier);
        key = parseIdentifierName();
        if (key == nullptr) return nullptr;
    }

    if (match(TokenKind::Colon)) {
        NodePtr value = parseBindingElement();
        if (value == nullptr) return nullptr;
        return std::make_unique<Property>(rangeFrom(start), std::move(key),
                                          std::move(value), computed, false);
    }

    if (identifierKey && (at(TokenKind::Comma) || at(TokenKind::RightBrace) ||
                          at(TokenKind::Assign))) {
        if (keyReservedEscaped) {
            error(key->range().start, "Reserved word cannot be a binding");
            return nullptr;
        }
        const auto* identifier = static_cast<const Identifier*>(key.get());
        // await / yield 在对应上下文中不能作简写属性的 IdentifierReference。
        if ((inGenerator_ && identifier->name == "yield") ||
            (inAsync_ && identifier->name == "await") ||
            (inStaticBlock_ && identifier->name == "await")) {
            error(identifier->range().start,
                  "'" + identifier->name +
                      "' is not a valid identifier reference here");
            return nullptr;
        }
        const SourceLocation valueStart = identifier->range().start;
        NodePtr value = std::make_unique<Identifier>(identifier->range(),
                                                     identifier->name);
        if (match(TokenKind::Assign)) {
            NodePtr right = parseAssignmentExpression();
            if (right == nullptr) return nullptr;
            value = std::make_unique<AssignmentPattern>(
                rangeFrom(valueStart), std::move(value), std::move(right));
        }
        return std::make_unique<Property>(rangeFrom(start), std::move(key),
                                          std::move(value), false, true);
    }

    error(current_.start, "Expected ':'");
    return nullptr;
}

NodePtr Parser::parseArrayPattern() {
    const SourceLocation start = current_.start;
    if (!expect(TokenKind::LeftBracket, "'['")) return nullptr;

    NodeList elements;
    while (!at(TokenKind::RightBracket) && !at(TokenKind::EndOfInput)) {
        if (at(TokenKind::Comma)) {
            elements.push_back(nullptr);
            advance();
            continue;
        }

        const bool rest = at(TokenKind::Ellipsis);
        NodePtr element = rest ? parseRestElement() : parseBindingElement();
        if (element == nullptr) return nullptr;
        elements.push_back(std::move(element));

        if (rest) {
            if (at(TokenKind::Comma)) {
                error(current_.start, "Rest element must be last");
                return nullptr;
            }
            break;
        }

        if (!match(TokenKind::Comma)) break;
    }

    if (!expect(TokenKind::RightBracket, "']'")) return nullptr;
    return std::make_unique<ArrayPattern>(rangeFrom(start),
                                          std::move(elements));
}

NodePtr Parser::convertToAssignmentPattern(NodePtr node) {
    switch (node->kind()) {
        case NodeKind::Identifier:
        case NodeKind::MemberExpression:
        // 内层赋值表达式已在解析时重解释为模式（如 `[{} = yield] = xs`），
        // 外层再次转换时直接沿用，避免被当作非法目标。
        case NodeKind::ObjectPattern:
        case NodeKind::ArrayPattern:
        case NodeKind::AssignmentPattern:
            return node;

        case NodeKind::ArrayExpression: {
            auto* array = static_cast<ArrayExpression*>(node.get());
            if (array->trailingCommaAfterSpread) {
                error(node->range().start,
                      "An elision may not follow an AssignmentRestElement");
                return nullptr;
            }
            NodeList elements;
            for (size_t i = 0; i < array->elements.size(); ++i) {
                NodePtr& element = array->elements[i];
                if (element == nullptr) {
                    elements.push_back(nullptr);
                    continue;
                }
                if (element->kind() == NodeKind::SpreadElement) {
                    if (i + 1 != array->elements.size()) {
                        error(element->range().start,
                              "Rest element must be last");
                        return nullptr;
                    }
                    auto* spread = static_cast<SpreadElement*>(element.get());
                    NodePtr argument =
                        convertToAssignmentPattern(std::move(spread->argument));
                    if (argument == nullptr) return nullptr;
                    if (argument->kind() == NodeKind::AssignmentPattern) {
                        error(argument->range().start,
                              "Rest element may not have an initializer");
                        return nullptr;
                    }
                    elements.push_back(std::make_unique<RestElement>(
                        element->range(), std::move(argument)));
                    continue;
                }
                NodePtr converted =
                    convertToAssignmentPattern(std::move(element));
                if (converted == nullptr) return nullptr;
                elements.push_back(std::move(converted));
            }
            return std::make_unique<ArrayPattern>(node->range(),
                                                  std::move(elements));
        }

        case NodeKind::ObjectExpression: {
            auto* object = static_cast<ObjectExpression*>(node.get());
            if (object->trailingCommaAfterSpread) {
                error(node->range().start,
                      "Rest property must be last");
                return nullptr;
            }
            NodeList properties;
            for (size_t i = 0; i < object->properties.size(); ++i) {
                NodePtr& property = object->properties[i];
                if (property->kind() == NodeKind::SpreadElement) {
                    if (i + 1 != object->properties.size()) {
                        error(property->range().start,
                              "Rest property must be last");
                        return nullptr;
                    }
                    auto* spread = static_cast<SpreadElement*>(property.get());
                    NodePtr argument =
                        convertToAssignmentPattern(std::move(spread->argument));
                    if (argument == nullptr) return nullptr;
                    if (argument->kind() == NodeKind::AssignmentPattern) {
                        error(argument->range().start,
                              "Rest element may not have an initializer");
                        return nullptr;
                    }
                    properties.push_back(std::make_unique<RestElement>(
                        property->range(), std::move(argument)));
                    continue;
                }

                auto* entry = static_cast<Property*>(property.get());
                if (entry->method ||
                    entry->propertyKind != PropertyKind::Init) {
                    error(entry->range().start, "Invalid assignment target");
                    return nullptr;
                }
                NodePtr value =
                    convertToAssignmentPattern(std::move(entry->value));
                if (value == nullptr) return nullptr;
                properties.push_back(std::make_unique<Property>(
                    entry->range(), std::move(entry->key), std::move(value),
                    entry->computed, entry->shorthand));
            }
            return std::make_unique<ObjectPattern>(node->range(),
                                                   std::move(properties));
        }

        case NodeKind::AssignmentExpression: {
            auto* assignment = static_cast<AssignmentExpression*>(node.get());
            if (assignment->op != AssignmentOperator::Assign) {
                error(node->range().start, "Invalid assignment target");
                return nullptr;
            }
            NodePtr left =
                convertToAssignmentPattern(std::move(assignment->left));
            if (left == nullptr) return nullptr;
            return std::make_unique<AssignmentPattern>(
                node->range(), std::move(left), std::move(assignment->right));
        }

        default:
            error(node->range().start, "Invalid assignment target");
            return nullptr;
    }
}

}  // namespace neo::frontend
